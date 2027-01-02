#include "client/http3/http3_client_internal.h"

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

#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_multiplexed_upload.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http3/http3_client_stream.h"
#include "client/pool/http_client_idle_lru.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "transport/quic/http3_datagram_queue.h"
#include "transport/quic/http3_quic_connection.h"
#include "transport/quic/http3_quic_driver.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] bool can_fallback_from_http3(const std::exception_ptr& failure, bool fallback, const stop_token& stop, const http_client_response_state& response, const client_exchange_deadline_tracker& deadlines, bool retired) noexcept {
    // A local admission timeout says nothing about the advertised endpoint.
    if (!fallback || retired || stop.stop_requested() || response.flags_.abandoned_ || deadlines.phase() != client_exchange_deadline_phase::connecting || deadlines.total_deadline().expired()) {
        return false;
    }
    const auto code = http_client_failure_code(failure);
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

bool http3_client_connection::retiring() const noexcept {
    // Path validation unlinks an otherwise idle connection but does not
    // release its pool slot. Other routes can still evict an idle sibling.
    return users_ == 0 && (!session_ || !session_->open_);
}

void http3_client_connection::on_idle_if_unused() noexcept {
    if (users_ == 0 && !fresh_ && !race_->selecting_ && session_ && session_->usable() && session_->streams_.empty() && !session_->migrating_) {
        pool_.link_idle(idle_node_, http_client_idle_kind::multiplexed);
    }
}

bool http3_client_connection::reclaimable() const noexcept {
    if (users_ != 0 || race_->selecting_ || race_->pending()) {
        return false;
    }
    return !session_ || (!session_->open_ && session_->io_tasks_ == 0 && session_->borrowed_operations_ == 0 && session_->streams_.empty());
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
    session_->streams_.for_each([](http3_client_stream& item) noexcept {
        if (item.response_.tunnel()) {
            item.owner_.cancel(item, make_error_code(http_client_errc::closing));
        }
    });
    if (session_->streams_.empty()) {
        session_->close();
    }
    session_->wake();
}

std::uint64_t http3_client_connection::connection_id() const noexcept {
    return session_ && session_->open_ ? session_->connection_id_ : 0;
}

void http3_client_connection::shutdown() noexcept {
    if (std::exchange(race_->retired_, true)) {
        return;
    }
    unlink_idle();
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
    const auto limit = pool_.config().http3_.max_concurrent_streams_.value();
    if (!session_) {
        return limit - (std::min)(users_, limit);
    }
    const auto& self = *session_;
    const auto occupied = (std::max)(self.streams_.size(), users_);
    return !self.retired_ && (!self.open_ || self.usable()) ? limit - (std::min)(occupied, limit) : 0;
}

auto http3_client_connection::session::prepare_stream_attempt(http3_client_stream& item, const http_client_request_storage& request, bool may_send_early) -> task<stream_admission> {
    bool awaiting_settings = !request.tunnel_protocol().empty();
    for (;;) {
        check(item);
        if (!usable() || item.connection_generation_ != generation_) {
            co_return stream_admission::retry;
        }
        if (!quic_->handshake_completed() && (!may_send_early || early_rejected_)) {
            co_await item.signal_.wait();
            continue;
        }
        if (!quic_->http3_started()) {
            check_quic(quic_->start_http3());
            if (!quic_->http3_started()) {
                // Only peer credit can unblock the control streams.
                co_await item.signal_.wait();
                continue;
            }
            writer_.notify();
        }
        if (awaiting_settings) {
            const auto settings = quic_->http3().peer_settings();
            if (!settings) {
                co_await item.signal_.wait();
                continue;
            }
            if (!settings->enable_connect_protocol_) {
                co_return stream_admission::extended_connect_unavailable;
            }
            awaiting_settings = false;
        }
        if (streams_.active_.size() < pool_.config().http3_.max_concurrent_streams_.value()) {
            if (auto id = quic_->open_request_stream()) {
                streams_.assign(item, *id);
                co_return stream_admission::opened;
            }
        }
        co_await item.signal_.wait();
    }
}

task<void> http3_client_connection::session::run_stream_exchange(http3_client_stream& item, const http_client_request_storage& request, std::string_view alt_used) {
    auto& response = item.response_;
    submit_request_head(item, request, alt_used);
    response.flags_.request_written_ = true;
    response.note_alt_svc_request_start();
    item.begin_write();
    (void)co_await item.flush_output(http_stream_end::keep_open);
    item.end_write();
    if (!request.body().empty()) {
        if (co_await item.send_body(request.body()) && !item.failed() && !item.retry_ && !item.stop_sending_error_) {
            (void)co_await item.finish_upload();
        }
        response.exchange_control()->finish_body_write();
    }
    if (!response.flags_.head_ready_) {
        item.read_progress();
    }
    const auto* upload = response.upload();
    const auto retire_upload = [this, &item, upload] {
        if (upload->output_.stopped_ && !upload->output_.ended_ && !item.stop_sending_error_ && !item.failed() && !item.retry_) {
            quic_->reset_send_stream(*item.id_, http3_error_code::no_error);
            writer_.notify();
        }
    };
    if (auto* output = response.output()) {
        co_await run_multiplexed_client_upload(item, changed_);
        if (upload && upload->abandoned_) {
            retire_upload();
        }
        if (response.tunnel_receive_ended() && (output->ended_ || output->stopped_)) {
            item.done_ = true;
        }
    }
    while (item.pending()) {
        check(item);
        co_await item.signal_.wait();
    }
    check(item);
    // A final response can stop the producer without STOP_SENDING. Unlike
    // explicit abandonment, wait for the full response before resetting the
    // unfinished request half so the peer can finish its response body.
    if (upload && !upload->abandoned_) {
        retire_upload();
    }
}

task<client_attempt_result> http3_client_connection::execute(client_request_execution& execution, std::string_view alt_used) {
    const auto& request = execution.request_;
    auto& response = execution.response_;
    const auto& stop = execution.stop_;
    const bool may_send_early = execution.may_send_early();
    const bool fallback = execution.alternative() != nullptr;
    try {
        co_await select_endpoint(may_send_early, execution);
    } catch (...) {
        if (can_fallback_from_http3(std::current_exception(), fallback, stop, response, execution.deadlines_, race_->retired_)) {
            co_return client_attempt_status::alternative_failed;
        }
        throw;
    }
    // A reused session skipped DNS. It may retire while the opening waits.
    if (auto* websocket = request.websocket(); websocket && !websocket->opening_.link_.linked()) {
        const auto id = connection_id();
        const auto& remote = session_->remote_;
        const dns_resolve_result peer{.literal_ = asio::ip::tcp::endpoint(remote.address(), remote.port())};
        co_await pool_.acquire_websocket_opening(websocket->opening_, peer, execution);
        if (!session_ || !session_->usable() || connection_id() != id) {
            co_return client_attempt_status::unprocessed;
        }
    }
    auto& self = *session_;
    http3_client_stream item(self, response, execution.deadlines_);
    const auto cancel_stream = [&item]() noexcept {
        item.abandon(false);
    };
    http_client_response_cancellation cancellation(response, cancel_stream);
    cancellation.arm(stop);
    if (!self.usable()) {
        try {
            co_await self.ensure_connected(route_.host_, may_send_early, item, stop);
        } catch (...) {
            if (can_fallback_from_http3(std::current_exception(), fallback, stop, response, item.deadlines_, self.retired_)) {
                co_return client_attempt_status::alternative_failed;
            }
            throw;
        }
    }
    if (request.udp_tunnel() && !response.tunnel()->http3_datagrams_) {
        response.tunnel()->http3_datagrams_ = http_client_tunnel_state::http3_datagram_box(response.memory_domain());
    }
    item.connection_generation_ = self.generation_;
    self.capture_connection_info(response, self.requests_ != 0);
    item.schedule();
    const auto admission = co_await self.prepare_stream_attempt(item, request, may_send_early);
    if (admission == session::stream_admission::extended_connect_unavailable) {
        co_return client_attempt_status::extended_connect_unavailable;
    }
    if (admission == session::stream_admission::retry) {
        co_return client_attempt_status::unprocessed;
    }
    self.capture_connection_info(response, self.requests_++ != 0);
    item.alternative_ = execution.alternative();
    item.early_ = !self.quic_->handshake_completed();
    item.begin_exchange(self.input_packets_);
    try {
        co_await self.run_stream_exchange(item, request, alt_used);
    } catch (const client_failure_exception&) {
        if (!item.connection_lost_) {
            throw;
        }
        co_return client_connection_loss{std::current_exception()};
    }
    co_return item.retry_.value_or(client_attempt_status::complete);
}

task<void> http3_client_connection::migrate(ip_address local_address, std::uint16_t port, const operation_deadline& timeout, stop_token stop) {
    if (stop.stop_requested()) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 migration cancelled");
    }
    // The shared deadline may have elapsed while migrating an earlier
    // session. This one has not started migration and must remain usable.
    if (timeout.expired()) {
        throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/3 migration timed out");
    }
    if (!session_) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 endpoint selection is in progress");
    }
    auto& self = *session_;
    session::operation_lease borrowed(self);
    if (!self.usable() || !self.quic_->handshake_completed()) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "migration requires an authenticated active HTTP/3 connection");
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
    const auto cancel_migration = [&self]() noexcept {
        self.migration_cancelled_ = true;
        if (self.open_) {
            self.close(std::make_error_code(std::errc::operation_canceled));
        }
    };
    worker_cancellation_registration cancellation(self.pool_.worker(), stop, cancel_migration);
    bool worker_stopping = false;
    const auto check = [&] {
        if (self.migration_cancelled_ || stop.stop_requested() || timeout.expired() || !self.open_ || self.retired_ || worker_stopping) {
            const auto code = self.retired_ || worker_stopping
                ? make_error_code(http_client_errc::closing)
                : self.migration_cancelled_ || stop.stop_requested()
                ? std::make_error_code(std::errc::operation_canceled)
                : timeout.expired()
                ? std::make_error_code(std::errc::timed_out)
                : make_error_code(http_client_errc::io_error);
            if (self.open_) {
                self.close(code);
            }
            throw client_failure_exception(code, "HTTP/3 migration stopped");
        }
    };
    check();
    auto replacement = std::make_unique<asio::ip::udp::socket>(self.pool_.io_context());
    asio::ip::udp::endpoint local;
    try {
        const asio::ip::udp::endpoint requested(to_asio_address(local_address), port);
        if (requested.protocol() != self.remote_.protocol()) {
            throw client_failure_exception(make_error_code(http_client_errc::connect_failed), "HTTP/3 migration address family mismatch");
        }
        replacement->open(requested.protocol());
        replacement->bind(requested);
        replacement->connect(self.remote_);
        replacement->non_blocking(true);
        local = replacement->local_endpoint();
    } catch (const client_failure_exception&) {
        throw;
    } catch (const std::system_error&) {
        throw client_failure_exception(make_error_code(http_client_errc::connect_failed), "HTTP/3 migration socket setup failed");
    }
    worker_timer_registration timer;
    if (const auto deadline = timeout.deadline()) {
        worker_stopping = !timer.schedule(self.pool_.worker(), *deadline, [&self, &worker_stopping](worker_timer_status outcome) noexcept {
            worker_stopping = outcome == worker_timer_status::cancelled;
            self.changed_.notify();
        });
    }
    const auto next_buffer = 1 - self.active_receive_buffer_;
    self.receive_buffers_[next_buffer].resize(http3_max_udp_payload_bytes);
    for (;;) {
        check();
        // HANDSHAKE_DONE and spare connection IDs arrive from the peer.
        // There is no migration output to flush until migrate() succeeds.
        if (!self.handshake_confirmed_) {
            co_await self.changed_.wait();
            continue;
        }
        const auto result = self.quic_->migrate(self.path(local, self.remote_), http3_quic_now());
        if (result.status_ == http3_quic_status::accepted) {
            break;
        }
        if (result.status_ != http3_quic_status::would_block) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "peer or QUIC state forbids active migration");
        }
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
    if (self.old_socket_->is_open()) {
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
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 datagram session is retired");
    }
    auto& self = *session_;
    session::operation_lease borrowed(self);
    auto* const tunnel = response.accepted_tunnel();
    auto* item = response.bound_stream<http3_client_stream>();
    if (!item || &item->owner_ != &self || item->connection_generation_ != self.generation_ || tunnel == nullptr) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 datagram stream is closed");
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
            item->timeout();
            throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/3 datagram output timeout");
        }
        const auto status = self.quic_->submit_datagram(stream_id, bytes);
        if (status == http3_quic_status::accepted) {
            item->deadlines_.on_send_progress(false);
            item->schedule();
            self.writer_.notify();
            co_return true;
        }
        if (status == http3_quic_status::invalid_state) {
            co_return false;
        }
        if (status != http3_quic_status::would_block) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/3 datagram submission failed");
        }
        // Only a blocked submission needs a wakeup. Keep the original
        // deadline and reacquire the stream after each suspension.
        if (const auto deadline = bound.deadline(); deadline && !timer.registered()) {
            if (!timer.schedule(self.pool_.worker(), *deadline, [&self](worker_timer_status) noexcept {
                self.changed_.notify();
            })) {
                throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP/3 datagram output");
            }
        }
        co_await self.changed_.wait();
        item = response.bound_stream<http3_client_stream>();
        if (!item || &item->owner_ != &self || item->id_ != stream_id || item->connection_generation_ != self.generation_) {
            response.rethrow_response_failure();
            throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 datagram stream retired");
        }
    }
}

void http3_client_stream::reprioritize(http_priority priority) {
    if (connection_generation_ != owner_.generation_ || !owner_.open_ || !owner_.quic_ || owner_.quic_->closed() || failed()) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 response connection is retired");
    }
    require_http3_accepted(owner_.quic_->submit_priority_update(*id_, {.urgency_ = priority.urgency_, .incremental_ = priority.incremental_}));
    owner_.writer_.notify();
}

void http3_datagram_queue_deleter::operator()(http3_datagram_queue<http_client_in_flight_reservation>* queue) const noexcept {
    delete queue;
}

std::optional<std::string> http_client_tunnel_state::take_http3_datagram() noexcept {
    return http3_datagrams_ ? http3_datagrams_->take_payload() : std::nullopt;
}

}  // namespace ruvia::detail

#endif
