#include "http3_client_internal.h"

#ifdef RUVIA_ENABLE_HTTP3

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/ip/udp.hpp>

#include "http3_datagram_queue.h"
#include "http3_quic_driver.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "http_client_multiplexed.h"
#include "http_client_pool.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] bool can_fallback_from_http3(std::exception_ptr failure, bool fallback, stop_token stop, const http_client_response_state& response, const operation_deadline& timeout, bool retired) noexcept {
    if (!fallback || retired || stop.stop_requested() || response.flags_.abandoned_ || timeout.expired()) {
        return false;
    }
    const auto code = http_client_failure_code(std::move(failure));
    return code == make_error_code(http_client_errc::io_error) || code == make_error_code(http_client_errc::connect_failed) || code == make_error_code(http_client_errc::resolve_failed) || code == make_error_code(http_client_errc::tls_failed) || code == make_error_code(http_client_errc::protocol_unavailable) || code == std::make_error_code(std::errc::timed_out);
}

}  // namespace

bool http3_client_connection::active() const noexcept {
    return session_ && session_->usable() && session_->quic_->handshake_completed();
}

http3_client_connection::http3_client_connection(http_client_pool& pool, http3_client_tls& tls, std::size_t index, std::uint64_t serial, std::string_view host, std::uint16_t port, std::string_view server_name) :
    idle_node_{.pool_ = &pool, .owner_ = this, .evict_ = &evict_idle_callback},
    pool_(pool),
    tls_(tls),
    route_{.host_ = std::string(host), .port_ = port, .server_name_ = std::string(server_name)},
    index_(index),
    serial_(serial),
    session_(std::make_unique<session>(pool, this, tls_, route_, index)),
    race_(std::make_unique<address_race>(pool, tls_, route_, index)) {}

http3_client_connection::~http3_client_connection() {
    unlink_idle();
}

void http3_client_connection::evict_idle_callback(void* owner) noexcept {
    static_cast<http3_client_connection*>(owner)->close();
}

void http3_client_connection::unlink_idle() noexcept {
    pool_.unlink_idle(idle_node_);
}

bool http3_client_connection::serves(std::string_view host, std::uint16_t port, std::string_view server_name) const noexcept {
    return !race_->retired_ && route_.port_ == port && http_ascii_equals_ignore_case(route_.host_, host) && http_ascii_equals_ignore_case(route_.server_name_, server_name);
}

std::optional<asio::ip::udp::endpoint> http3_client_connection::peer_endpoint() const noexcept {
    if (!session_ || !session_->open_) {
        return std::nullopt;
    }
    return session_->remote_;
}

bool http3_client_connection::connecting() const noexcept {
    return race_->selecting_;
}

bool http3_client_connection::admits_connecting_request() const noexcept {
    return race_->selecting_ && !race_->retired_ && users_ < pool_.config().http3_.max_concurrent_streams_;
}

bool http3_client_connection::idle() const noexcept {
    return !fresh_ && !race_->selecting_ && session_ && session_->usable() && session_->has_no_streams() && !session_->migrating_;
}

void http3_client_connection::on_idle_if_unused() noexcept {
    if (users_ == 0 && !fresh_ && idle()) {
        session_->begin_idle();
    }
}

bool http3_client_connection::reclaimable() const noexcept {
    if (users_ != 0 || race_->selecting_ || race_->pending()) {
        return false;
    }
    return !session_ || (!session_->open_ && session_->io_tasks_ == 0 && session_->borrowed_operations_ == 0 && session_->has_no_streams());
}

void http3_client_connection::close() noexcept {
    unlink_idle();
    race_->cancel(make_error_code(http_client_errc::io_error));
    if (session_) {
        session_->close();
    }
}

void http3_client_connection::retire_addresses() noexcept {
    unlink_idle();
    if (race_->selecting_) {
        race_->cancel(make_error_code(http_client_errc::io_error));
    }
    if (!session_) {
        return;
    }
    session_->draining_ = true;
    session_->connect_endpoint_.reset();
    session_->active_streams_.for_each([self = session_.get()](session::stream& item) noexcept {
        if (item.response_.tunnel()) {
            self->cancel(item, make_error_code(http_client_errc::closing));
        }
    });
    session_->unassigned_.for_each([self = session_.get()](session::stream& item) noexcept {
        if (item.response_.tunnel()) {
            self->cancel(item, make_error_code(http_client_errc::closing));
        }
    });
    if (session_->has_no_streams()) {
        session_->close();
    }
    session_->wake();
}

std::uint64_t http3_client_connection::connection_id() const noexcept {
    return session_ && session_->open_ ? session_->connection_id_ : 0;
}

void http3_client_connection::shutdown() noexcept {
    unlink_idle();
    race_->retired_ = true;
    (void)race_->selection_.close();
    race_->cancel(make_error_code(http_client_errc::closing));
    if (session_) {
        session_->retired_ = true;
        (void)session_->connect_slots_.close();
        session_->close(make_error_code(http_client_errc::closing));
    }
}

task<void> http3_client_connection::join() {
    while (session_ && (session_->io_tasks_ != 0 || session_->borrowed_operations_ != 0)) {
        co_await session_->changed_.wait();
    }
}

std::size_t http3_client_connection::available() const noexcept {
    if (race_->selecting_ || race_->retired_) {
        return 0;
    }
    const auto limit = pool_.config().http3_.max_concurrent_streams_;
    if (!session_) {
        return limit - (std::min)(users_, limit);
    }
    const auto& self = *session_;
    const auto occupied = (std::max)(self.total_stream_count(), users_);
    return !self.retired_ && (!self.open_ || self.usable()) ? limit - (std::min)(occupied, limit) : 0;
}

void http3_client_connection::abandon(http_client_response_state& response, bool malformed) noexcept {
    const auto* ex = response.exchange_control();
    if (ex == nullptr) {
        return;
    }
    if (session_ && ex->connection_generation_ == session_->generation_) {
        if (auto* item = session_->active_streams_.find(ex->stream_id_); item != nullptr && &item->response_ == &response) {
            session_->cancel(*item, std::make_error_code(std::errc::operation_canceled), malformed ? http3_error_code::message_error : http3_error_code::request_cancelled);
            return;
        }
    }
    if (ex->cancellation_ticket_ != 0) {
        pool_.cancel_operation_by_id(ex->cancellation_ticket_);
    }
}

void http3_client_connection::release_response_credit(http_client_response_state& response) noexcept {
    if (session_) {
        session_->release(response);
    } else {
        response.body_.data_credit_.reset();
    }
}

task<void> http3_client_connection::session::prepare_stream_attempt(stream& item, const http_client_request_storage& request, bool may_send_early, unsigned attempt, const operation_deadline& attempt_acquire) {
    while (!quic_->handshake_completed() && (!may_send_early || attempt != 0 || early_rejected_)) {
        check(item);
        co_await item.signal_.wait();
    }
    while (!quic_->http3_started()) {
        check(item);
        check_quic(quic_->start_http3());
        writer_.notify();
        if (!quic_->http3_started()) {
            co_await item.signal_.wait();
        }
    }
    if (request.is_tunnel() && !request.tunnel_protocol().empty()) {
        while (!quic_->http3().peer_settings()) {
            check(item);
            co_await item.signal_.wait();
        }
        if (!quic_->http3().peer_settings()->enable_connect_protocol_) {
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "peer disabled extended CONNECT");
        }
    }
    for (;;) {
        check(item);
        if (attempt_acquire.expired()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 stream admission timed out");
        }
        if (!usable()) {
            if (attempt == 0) {
                item.retry_ = true;
                co_return;
            }
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 session is draining");
        }
        if (active_streams_.size() < pool_.config().http3_.max_concurrent_streams_) {
            if (auto id = quic_->open_request_stream()) {
                bind_stream_id(item, *id);
                co_return;
            }
        }
        co_await item.signal_.wait();
    }
}

task<void> http3_client_connection::session::run_stream_exchange(stream& item, const http_client_request_storage& request, std::string_view alt_used, http_client_response_state& response) {
    submit_request_head(item, request, alt_used);
    response.flags_.request_written_ = true;
    response.note_alt_svc_request_start();
    co_await flush_stream(item);
    if (!request.body().empty()) {
        if (co_await send_body(item, request.body()) && !item.retry_ && !item.write_stopped_) {
            require_http3_accepted(quic_->http3().finish_request(*item.id_));
            item.request_end_submitted_ = true;
            link_fin_flush(item);
            co_await flush_stream(item);
        }
    }
    if (!response.flags_.head_ready_) {
        read_progress(item);
    }
    if (auto* output = response.output()) {
        co_await run_multiplexed_client_upload(
            response,
            item.signal_,
            multiplexed_client_upload_ops{
                .context_ = &item,
                .wake_ = +[](void* target) noexcept {
            static_cast<session::stream*>(target)->signal_.notify();
        },
                .stopped_ = +[](void* target) {
            auto& target_item = *static_cast<session::stream*>(target);
            target_item.owner_.check(target_item);
            return false;
        },
                .release_content_ = +[](void* target) noexcept {
            auto& target_item = *static_cast<session::stream*>(target);
            return target_item.owner_.quic_->http3().release_request_content(*target_item.id_) != http_request_content_release_status::closed;
        },
                .send_chunk_ = +[](void* target, std::string_view chunk) {
            auto& target_item = *static_cast<session::stream*>(target);
            return target_item.owner_.send_body(target_item, chunk);
        },
                .finish_upload_ = +[](void* target) {
            auto& target_item = *static_cast<session::stream*>(target);
            return target_item.owner_.finish_upload(target_item);
        },
            });
        if (const auto* upload = response.upload(); upload && upload->abandoned_ && !output->ended_ && item.id_.has_value()) {
            quic_->reset_send_stream(*item.id_, http3_error_code::no_error);
            writer_.notify();
        }
        if (response.tunnel_receive_ended() && (output->ended_ || output->stopped_)) {
            item.done_ = true;
        }
    }
    while (response.informational_active() || (!item.done_ && !item.retry_)) {
        check(item);
        co_await item.signal_.wait();
    }
    check(item);
}

void http3_client_connection::session::validate_retry_eligibility(const stream& item, const http_client_response_state& response, bool may_send_early, bool reused_retry, unsigned attempt) const {
    if (reused_retry) {
        return;
    }
    if (usable()) {
        if ((!may_send_early && !item.rejected_) || attempt != 0 || (item.id_.has_value() && response.has_output())) {
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 early request replay exhausted");
        }
    } else if (attempt != 0 || (item.id_.has_value() && response.has_output())) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 request was not processed by the server (GOAWAY)");
    }
}

task<void> http3_client_connection::session::reconnect_for_retry(std::string_view host, const client_exchange_deadline_tracker& initial_deadlines, stop_token stop, http_client_response_state& response, http_client_exchange_control_state& ex) {
    if (!usable()) {
        client_exchange_deadline_tracker retry_deadlines = initial_deadlines;
        const auto retry_acquire = retry_deadlines.begin_acquire();
        const auto connect_bound = retry_deadlines.connect_deadline().constrained_by(retry_acquire.timeout());
        co_await connect_handshake(host, false, connect_bound, retry_acquire, stop, &response.flags_.abandoned_);
        ex.connection_generation_ = generation_;
        capture_connection_info(response, false);
    } else if (ex.connection_generation_ != generation_) {
        ex.connection_generation_ = generation_;
        capture_connection_info(response, requests_ != 0);
    }
}

task<bool> http3_client_connection::execute(const http_client_request_storage& request, bool fallback, std::string_view alt_used, const client_exchange_deadline_tracker& initial_deadlines, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& response) {
    const std::string_view host = route_.host_;
    if (request.is_upgrade()) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP/1 Upgrade is unavailable over HTTP/3");
    }
    if (request.options_.fresh_connection_) {
        close();
    }
    const bool may_send_early = !request.options_.fresh_connection_ && is_http_method_safe(request.method()) && !request.has_body() && !response.has_output();
    try {
        co_await select_endpoint(may_send_early, initial_deadlines, acquire_timeout, stop, response);
    } catch (...) {
        if (can_fallback_from_http3(std::current_exception(), fallback, stop, response, initial_deadlines.total_deadline(), race_->retired_)) {
            co_return false;
        }
        throw;
    }
    auto& self = *session_;
    auto& ex = response.ensure_exchange_control();
    client_exchange_deadline_tracker initial_stream_deadlines = initial_deadlines;
    (void)initial_stream_deadlines.begin_connect();
    session::stream item(self, response, initial_stream_deadlines);
    item.target_ = request.target();
    item.origin_ = self.pool_.policy().addresses_origin(request);
    item.websocket_ = request.websocket();
    self.link_unassigned(item);
    self.idle_timer_.cancel();
    response.flags_.transport_ = http_client_response_transport::http3;
    ex.connection_index_ = self.index_;
    ex.connection_serial_ = serial_;
    response.head_.request_method_ = classify_http_method(request.method());
    struct registration final {
        session& owner_;
        session::stream& item_;
        ~registration() {
            if (item_.response_.informational_active()) {
                item_.response_.request_informational_stop();
            }
            item_.timer_.cancel();
            owner_.release(item_.response_);
            if (!item_.done_) {
                owner_.reset_stream(item_);
            }
            owner_.unregister_stream(item_);
            owner_.changed_.notify();
            if (owner_.race_signal_) {
                owner_.race_signal_->notify();
            }
            if (owner_.draining_ && owner_.has_no_streams() && owner_.open_) {
                owner_.close();
            } else {
                owner_.begin_idle();
            }
        }
    } registered{self, item};
    const auto cancel_stream = +[](void* target) noexcept {
        auto& target_item = *static_cast<session::stream*>(target);
        target_item.owner_.cancel(target_item, std::make_error_code(std::errc::operation_canceled));
    };
    http_client_response_cancellation cancellation(self.pool_, response, &item, cancel_stream);
    cancellation.arm(stop);
    try {
        if (!self.usable()) {
            const auto connect_bound = initial_deadlines.connect_deadline().constrained_by(acquire_timeout.timeout());
            co_await self.connect_handshake(host, may_send_early, connect_bound, acquire_timeout, stop, &response.flags_.abandoned_);
        }
    } catch (...) {
        if (can_fallback_from_http3(std::current_exception(), fallback, stop, response, initial_deadlines.total_deadline(), self.retired_)) {
            response.reset_for_retry();
            response.flags_.transport_ = http_client_response_transport::unassigned;
            co_return false;
        }
        throw;
    }
    ex.connection_generation_ = self.generation_;
    self.capture_connection_info(response, self.requests_ != 0);
    if (request.udp_tunnel()) {
        if (auto* const tunnel = response.tunnel(); tunnel && !tunnel->http3_datagrams_) {
            tunnel->http3_datagrams_ = http_client_tunnel_state::http3_datagram_box(response.memory_domain());
        }
    }
    for (unsigned attempt = 0; attempt != 2; ++attempt) {
        item.deadlines_ = initial_deadlines;
        const auto attempt_acquire = attempt == 0 ? item.deadlines_.begin_acquire(acquire_timeout) : item.deadlines_.begin_acquire();
        self.schedule(item);
        co_await self.prepare_stream_attempt(item, request, may_send_early, attempt, attempt_acquire);
        bool reused_retry = false;
        if (!item.retry_) {
            ex.stream_id_ = *item.id_;
            const bool reused = self.requests_++ != 0;
            self.capture_connection_info(response, reused);
            item.early_ = !self.quic_->handshake_completed();
            item.deadlines_.begin_exchange(false);
            self.schedule(item);
            std::exception_ptr attempt_failure;
            try {
                co_await self.run_stream_exchange(item, request, alt_used, response);
            } catch (...) {
                self.reset_stream(item);
                attempt_failure = std::current_exception();
            }
            if (attempt_failure != nullptr) {
                const bool connection_lost = !self.usable() || ex.connection_generation_ != self.generation_;
                if (reused && connection_lost && attempt == 0 && !self.retired_ && !initial_deadlines.total_deadline().expired() && !stop.stop_requested() && can_retry_reused_connection_request(http_client_failure_code(attempt_failure), request, response)) {
                    reused_retry = true;
                    item.retry_ = true;
                } else {
                    std::rethrow_exception(attempt_failure);
                }
            }
        }
        if (!item.retry_) {
            co_return true;
        }
        self.validate_retry_eligibility(item, response, may_send_early, reused_retry, attempt);
        self.reset_stream(item);
        self.release_stream_id(item);
        item.reset_for_retry();
        response.reset_for_retry();
        self.release(response);
        co_await self.reconnect_for_retry(host, initial_deadlines, stop, response, ex);
    }
    throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 request attempts exhausted");
}

task<void> http3_client_connection::migrate(ip_address local_address, std::uint16_t port, const operation_deadline& timeout, stop_token stop) {
    if (stop.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 migration cancelled");
    }
    if (!session_) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 endpoint selection is in progress");
    }
    auto& self = *session_;
    session::operation_lease borrowed(self);
    if (!self.usable() || !self.quic_->handshake_completed()) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "migration requires an authenticated active HTTP/3 connection");
    }
    if (self.migrating_ || self.old_socket_) {
        throw std::logic_error("HTTP/3 path migration is already active");
    }
    unlink_idle();
    self.migrating_ = true;
    struct migration_guard final {
        http3_client_connection& owner_connection_;
        session& owner_;
        ~migration_guard() {
            owner_.migrating_ = false;
            owner_connection_.on_idle_if_unused();
        }
    } guard{*this, self};
    self.migration_cancelled_ = false;
    const auto cancel_migration = +[](void* target) noexcept {
        auto& target_session = *static_cast<session*>(target);
        target_session.migration_cancelled_ = true;
        target_session.close(std::make_error_code(std::errc::operation_canceled));
    };
    http_client_cancellation_guard cancellation(self.pool_, &self, cancel_migration);
    cancellation.arm(stop);
    const auto check = [&] {
        if (self.migration_cancelled_ || stop.stop_requested() || timeout.expired() || !self.open_ || self.retired_) {
            const auto code = self.retired_
                ? make_error_code(http_client_errc::closing)
                : self.migration_cancelled_ || stop.stop_requested()
                ? std::make_error_code(std::errc::operation_canceled)
                : timeout.expired()
                ? std::make_error_code(std::errc::timed_out)
                : make_error_code(http_client_errc::io_error);
            self.close(code);
            throw http_client_error(code, "HTTP/3 migration stopped");
        }
    };
    check();
    auto replacement = std::make_unique<asio::ip::udp::socket>(self.pool_.io_context());
    asio::ip::udp::endpoint local;
    try {
        const asio::ip::udp::endpoint requested(to_asio_address(local_address), port);
        if (requested.protocol() != self.remote_.protocol()) {
            throw http_client_error(make_error_code(http_client_errc::connect_failed), "HTTP/3 migration address family mismatch");
        }
        replacement->open(requested.protocol());
        replacement->bind(requested);
        replacement->connect(self.remote_);
        local = replacement->local_endpoint();
    } catch (const http_client_error&) {
        throw;
    } catch (const std::system_error&) {
        throw http_client_error(make_error_code(http_client_errc::connect_failed), "HTTP/3 migration socket setup failed");
    }
    worker_timer_registration timer;
    if (const auto deadline = timeout.deadline()) {
        (void)timer.schedule(self.pool_.worker(), *deadline, [&self](worker_timer_status) noexcept {
            self.changed_.notify();
        });
    }
    const auto next_buffer = 1 - self.active_receive_buffer_;
    self.receive_buffers_[next_buffer].resize(http3_max_udp_payload_bytes);
    for (;;) {
        check();
        if (!self.handshake_confirmed_) {
            self.writer_.notify();
            co_await self.changed_.wait();
            continue;
        }
        const auto result = self.quic_->migrate(self.path(local, self.remote_), http3_quic_now());
        if (result.status_ == http3_quic_status::accepted) {
            break;
        }
        if (result.status_ != http3_quic_status::would_block) {
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "peer or QUIC state forbids active migration");
        }
        self.writer_.notify();
        co_await self.changed_.wait();
    }
    self.old_local_ = self.local_;
    self.old_socket_ = std::move(self.socket_);
    self.socket_ = std::move(replacement);
    self.local_ = local;
    ++self.io_tasks_;
    std::exception_ptr spawn_failure;
    try {
        self.pool_.tasks().spawn(self.receive(*self.socket_, self.local_, self.receive_buffers_[next_buffer]));
    } catch (...) {
        spawn_failure = std::current_exception();
    }
    if (spawn_failure) {
        --self.io_tasks_;
        self.close();
        while (self.io_tasks_ != 0) {
            co_await self.changed_.wait();
        }
        self.old_socket_.reset();
        std::rethrow_exception(spawn_failure);
    }
    self.writer_.notify();
    std::exception_ptr failure;
    try {
        for (;;) {
            check();
            if (to_asio_udp_endpoint(self.quic_->current_path().local_) == self.local_) {
                break;
            }
            co_await self.changed_.wait();
        }
        while (self.sending_socket_ == self.old_socket_.get()) {
            check();
            co_await self.changed_.wait();
        }
    } catch (...) {
        failure = std::current_exception();
    }
    std::error_code ignored;
    if (self.old_socket_) {
        self.old_socket_->close(ignored);
    }
    while (self.io_tasks_ > (self.open_ ? std::size_t{2} : std::size_t{0})) {
        co_await self.changed_.wait();
    }
    self.old_socket_.reset();
    self.active_receive_buffer_ = next_buffer;
    if (!failure) {
        check();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

task<bool> http3_client_connection::send_datagram(http_client_response_state& response, std::span<const std::byte> bytes) {
    if (!session_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 datagram session is retired");
    }
    auto& self = *session_;
    session::operation_lease borrowed(self);
    const auto* ex = response.exchange_control();
    auto* const tunnel = response.accepted_tunnel();
    auto* item = ex != nullptr ? self.active_streams_.find(ex->stream_id_) : nullptr;
    if (!item || &item->response_ != &response || ex->connection_generation_ != self.generation_ || tunnel == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 datagram stream is closed");
    }
    if (!tunnel->http3_native_datagrams_) {
        co_return false;
    }
    const auto bound = item->deadlines_.single_write_deadline();
    worker_timer_registration timer;
    const auto stream_id = *item->id_;
    for (;;) {
        self.check(*item);
        if (bound.expired()) {
            self.handle_stream_timeout(*item);
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 datagram output timeout");
        }
        const auto status = self.quic_->submit_datagram(stream_id, bytes);
        if (status == http3_quic_status::accepted) {
            item->deadlines_.on_send_progress(false);
            self.schedule(*item);
            self.writer_.notify();
            co_return true;
        }
        if (status == http3_quic_status::invalid_state) {
            co_return false;
        }
        if (status != http3_quic_status::would_block) {
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 datagram submission failed");
        }
        // Only a blocked submission needs a wakeup. Keep the original
        // deadline and reacquire the stream after each suspension.
        if (const auto deadline = bound.deadline(); deadline && !timer.registered()) {
            (void)timer.schedule(self.pool_.worker(), *deadline, [&self](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    self.changed_.notify();
                }
            });
        }
        co_await self.changed_.wait();
        const auto* current_ex = response.exchange_control();
        item = current_ex != nullptr ? self.active_streams_.find(stream_id) : nullptr;
        if (!item || &item->response_ != &response || current_ex->connection_generation_ != self.generation_) {
            response.rethrow_response_failure();
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 datagram stream retired");
        }
    }
}

void http3_client_connection::reprioritize(http_client_response_state& response, http_priority priority) {
    if (!session_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 response connection is retired");
    }
    auto& self = *session_;
    const auto* ex = response.exchange_control();
    if (ex == nullptr || ex->connection_generation_ != self.generation_ || !self.open_ || !self.quic_ || self.quic_->closed()) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 response connection is retired");
    }
    auto* item = self.active_streams_.find(ex->stream_id_);
    if (item == nullptr || &item->response_ != &response || item->failed()) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 response connection is retired");
    }
    require_http3_accepted(self.quic_->http3().submit_priority_update(*item->id_, {.urgency_ = priority.urgency_, .incremental_ = priority.incremental_}));
    self.writer_.notify();
}

void http3_datagram_queue_deleter::operator()(http3_datagram_queue<http_client_in_flight_reservation>* queue) const noexcept {
    delete queue;
}

std::optional<std::string> http_client_tunnel_state::take_http3_datagram() noexcept {
    return http3_datagrams_ ? http3_datagrams_->take_payload() : std::nullopt;
}

}  // namespace ruvia::detail

#endif
