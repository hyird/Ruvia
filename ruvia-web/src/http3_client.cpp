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
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <openssl/ssl.h>

#include "client_happy_eyeballs.h"
#include "http3_client_connection.h"
#include "http3_datagram_queue.h"
#include "http3_quic_driver.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "http_client_multiplexed.h"
#include "http_client_pool.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "http_multiplexed_stream_access.h"
#include "indexed_stream_table.h"
#include "inline_storage.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/client_tls.h"
#include "ruvia/crypto.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http3_quic_tls.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_body.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "tls.h"
#ifdef RUVIA_ENABLE_HTTP3

namespace ruvia::detail {
namespace {
using error_code = std::error_code;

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

void require_accepted(http_submit_status status) {
    if (status != http_submit_status::accepted) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
    }
}

void require_accepted(http_finish_status status) {
    if (status == http_finish_status::invalid_message) {
        throw http_client_error(make_error_code(http_client_errc::invalid_request), "HTTP/3 stream operation rejected");
    }
    if (status != http_finish_status::accepted) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
    }
}

[[nodiscard]] bool can_fallback_from_http3(std::exception_ptr failure, bool fallback, stop_token stop, const http_client_response_state& response, const operation_deadline& timeout, bool retired) noexcept {
    if (!fallback || retired || stop.stop_requested() || response.abandoned_ || timeout.expired()) {
        return false;
    }
    const auto code = http_client_failure_code(std::move(failure));
    return code == make_error_code(http_client_errc::io_error) || code == make_error_code(http_client_errc::connect_failed) || code == make_error_code(http_client_errc::resolve_failed) || code == make_error_code(http_client_errc::tls_failed) || code == make_error_code(http_client_errc::protocol_unavailable) || code == std::make_error_code(std::errc::timed_out);
}

struct free_ticket final {
    void operator()(SSL_SESSION* value) const noexcept {
        SSL_SESSION_free(value);
    }
};
}  // namespace

struct http3_client_tls::ticket final {
    explicit ticket(const http3_client_route& route) :
        host_(route.host_),
        port_(route.port_),
        server_name_(route.server_name_) {}
    [[nodiscard]] bool names(const http3_client_route& route) const noexcept {
        return port_ == route.port_ && host_ == route.host_ && server_name_ == route.server_name_;
    }
    std::string host_;
    std::uint16_t port_;
    std::string server_name_;
    std::array<std::uint8_t, 4096> params_{};
    std::size_t params_size_{};
    http3_peer_settings settings_{};
    bool settings_valid_{};
    std::unique_ptr<SSL_SESSION, free_ticket> session_;
    std::optional<asio::ip::udp::endpoint> endpoint_;
    std::uint64_t last_used_{};
};

http3_client_tls::http3_client_tls(http_client_pool& pool) :
    context_(asio::ssl::context::tls_client),
    tickets_(),
    capacity_((std::max)(pool.config().connection_limits_.max_idle_multiplexed_, std::size_t{1})) {
    try {
        configure_http3_client_tls_context(*context_.native_handle(), pool.config().tls_);
    } catch (const std::runtime_error& error) {
        throw http_client_error(make_error_code(http_client_errc::tls_failed), error.what());
    }
    SSL_CTX_set_session_cache_mode(context_.native_handle(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
}

http3_client_tls::~http3_client_tls() = default;

http3_client_tls::ticket* http3_client_tls::find(const http3_client_route& route) noexcept {
    for (auto& entry : tickets_) {
        if (entry.names(route)) {
            entry.last_used_ = ++clock_;
            return &entry;
        }
    }
    return nullptr;
}

http3_client_tls::ticket& http3_client_tls::store(const http3_client_route& route) {
    if (auto* existing = find(route)) {
        return *existing;
    }
    if (tickets_.size() < capacity_) {
        auto& entry = tickets_.emplace_back(route);
        entry.last_used_ = ++clock_;
        return entry;
    }
    auto& oldest = *std::ranges::min_element(tickets_, {}, &ticket::last_used_);
    ticket replacement(route);
    oldest.host_.swap(replacement.host_);
    oldest.server_name_.swap(replacement.server_name_);
    oldest.port_ = route.port_;
    oldest.params_size_ = 0;
    oldest.settings_valid_ = false;
    oldest.session_.reset();
    oldest.endpoint_.reset();
    oldest.last_used_ = ++clock_;
    return oldest;
}

void http3_client_tls::forget_endpoints() noexcept {
    for (auto& entry : tickets_) {
        entry.endpoint_.reset();
    }
}

class http3_client_connection::session final {
public:
    struct operation_lease final {
        explicit operation_lease(session& owner) noexcept :
            owner_(owner) {
            ++owner_.borrowed_operations_;
        }
        ~operation_lease() {
            owner_.release_work(owner_.borrowed_operations_);
        }
        session& owner_;
    };

    struct stream final {
        stream(session& owner, http_client_response_state& response, client_exchange_deadline_tracker deadlines) :
            owner_(owner),
            response_(response),
            deadlines_(deadlines),
            signal_(owner.pool_.worker()),
            input_mark_(owner.input_packets_) {}

        session& owner_;
        http_client_response_state& response_;
        client_exchange_deadline_tracker deadlines_;
        worker_signal signal_;
        std::uint64_t input_mark_{0};
        std::optional<http_stream_id> id_;
        std::optional<error_code> error_;
        std::exception_ptr failure_;
        http_client_stream_timer timer_;
        std::string_view target_;
        http_client_websocket_handshake* websocket_{};
        stream* prev_unassigned_{nullptr};
        stream* next_unassigned_{nullptr};
        stream* prev_fin_flush_{nullptr};
        stream* next_fin_flush_{nullptr};
        bool in_unassigned_{false};
        bool in_fin_flush_{false};
        bool origin_{true};
        bool done_{};
        bool early_{};
        bool retry_{};
        bool retry_425_{};
        bool rejected_{};
        bool reset_requested_{};
        bool write_stopped_{};
        bool request_end_submitted_{};
        bool request_end_flushed_{};
        std::optional<http3_error_code> stop_sending_error_;
    };

    session(http_client_pool& pool, http3_client_connection* owner_connection, http3_client_tls& shared_tls, const http3_client_route& route, std::size_t index) :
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

    ~session() {
        quic_.reset();
    }

    [[nodiscard]] bool has_no_streams() const noexcept {
        return active_streams_.empty() && unassigned_count_ == 0;
    }

    [[nodiscard]] std::size_t total_stream_count() const noexcept {
        return active_streams_.size() + unassigned_count_;
    }

    void unlink_owner_idle() noexcept {
        if (owner_connection_ != nullptr) {
            owner_connection_->unlink_idle();
        }
    }

    void link_unassigned(stream& item) noexcept {
        if (item.in_unassigned_) {
            return;
        }
        unlink_owner_idle();
        item.prev_unassigned_ = unassigned_tail_;
        item.next_unassigned_ = nullptr;
        if (unassigned_tail_ != nullptr) {
            unassigned_tail_->next_unassigned_ = &item;
        } else {
            unassigned_head_ = &item;
        }
        unassigned_tail_ = &item;
        item.in_unassigned_ = true;
        ++unassigned_count_;
    }

    void unlink_unassigned(stream& item) noexcept {
        if (!item.in_unassigned_) {
            return;
        }
        if (item.prev_unassigned_ != nullptr) {
            item.prev_unassigned_->next_unassigned_ = item.next_unassigned_;
        } else {
            unassigned_head_ = item.next_unassigned_;
        }
        if (item.next_unassigned_ != nullptr) {
            item.next_unassigned_->prev_unassigned_ = item.prev_unassigned_;
        } else {
            unassigned_tail_ = item.prev_unassigned_;
        }
        item.prev_unassigned_ = nullptr;
        item.next_unassigned_ = nullptr;
        item.in_unassigned_ = false;
        --unassigned_count_;
    }

    void wake_unassigned() noexcept {
        for (auto* item = unassigned_head_; item != nullptr; item = item->next_unassigned_) {
            item->signal_.notify();
        }
    }

    void link_fin_flush(stream& item) noexcept {
        if (item.in_fin_flush_ || item.request_end_flushed_) {
            return;
        }
        item.prev_fin_flush_ = fin_flush_tail_;
        item.next_fin_flush_ = nullptr;
        if (fin_flush_tail_ != nullptr) {
            fin_flush_tail_->next_fin_flush_ = &item;
        } else {
            fin_flush_head_ = &item;
        }
        fin_flush_tail_ = &item;
        item.in_fin_flush_ = true;
    }

    void unlink_fin_flush(stream& item) noexcept {
        if (!item.in_fin_flush_) {
            return;
        }
        if (item.prev_fin_flush_ != nullptr) {
            item.prev_fin_flush_->next_fin_flush_ = item.next_fin_flush_;
        } else {
            fin_flush_head_ = item.next_fin_flush_;
        }
        if (item.next_fin_flush_ != nullptr) {
            item.next_fin_flush_->prev_fin_flush_ = item.prev_fin_flush_;
        } else {
            fin_flush_tail_ = item.prev_fin_flush_;
        }
        item.prev_fin_flush_ = nullptr;
        item.next_fin_flush_ = nullptr;
        item.in_fin_flush_ = false;
    }

    void bind_stream_id(stream& item, http_stream_id id) {
        unlink_unassigned(item);
        item.id_ = id;
        (void)active_streams_.try_emplace(id, item);
    }

    void release_stream_id(stream& item) noexcept {
        unlink_fin_flush(item);
        if (item.id_) {
            (void)active_streams_.erase(*item.id_);
            item.id_.reset();
        }
        link_unassigned(item);
        wake_unassigned();
        changed_.notify();
    }

    void unregister_stream(stream& item) noexcept {
        unlink_unassigned(item);
        unlink_fin_flush(item);
        if (item.id_) {
            (void)active_streams_.erase(*item.id_);
            item.id_.reset();
            if (unassigned_count_ != 0) {
                wake_unassigned();
            }
        }
    }

    void wake_all_streams() noexcept {
        wake_unassigned();
        active_streams_.for_each([](stream& item) noexcept {
            item.signal_.notify();
        });
    }

    static int save_ticket(SSL* tls, SSL_SESSION* ticket) noexcept {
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

    http3_quic_path path(const asio::ip::udp::endpoint& local, const asio::ip::udp::endpoint& remote) const noexcept {
        return make_quic_path(local, remote);
    }

    void capture_connection_info(http_client_response_state& response, bool reused) const {
        if (response.connection_info_.id_ != connection_id_) {
            response.connection_info_.remote_ = ip_endpoint(peer_ip_, remote_.port());
            response.connection_info_.id_ = connection_id_;
        }
        response.connection_info_.reused_ = reused;
        response.connection_info_.connect_duration_ = reused ? std::chrono::steady_clock::duration{} : connect_duration_;
        response.connection_info_.tls_duration_ = reused ? std::chrono::steady_clock::duration{} : tls_duration_;
    }

    bool usable() const noexcept {
        return open_ && quic_ && !quic_->closed() && !draining_;
    }

    void wake() noexcept {
        changed_.notify();
        writer_.notify();
        wake_all_streams();
    }

    void close(error_code code = make_error_code(http_client_errc::io_error)) noexcept {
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
            for (auto* item = unassigned_head_; item != nullptr; item = item->next_unassigned_) {
                if (item->response_.informational_active()) {
                    item->response_.request_informational_stop();
                }
                if (!item->error_) {
                    item->error_ = code;
                }
            }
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

    void release_work(std::size_t& count) noexcept {
        --count;
        changed_.notify();
        if (race_signal_) {
            race_signal_->notify();
        }
        if (count == 0) {
            pool_.connection_retired();
        }
    }

    void begin_idle() noexcept {
        if (!open_ || !has_no_streams() || migrating_ || draining_) {
            return;
        }
        const auto link_owner_if_unused = [this]() noexcept {
            if (owner_connection_ != nullptr && owner_connection_->users_ == 0 && owner_connection_->idle() && !owner_connection_->idle_node_.linked_) {
                pool_.link_idle(owner_connection_->idle_node_, http_client_idle_kind::multiplexed);
            }
        };
        if (!pool_.config().idle_timeout_ || idle_timer_.registered()) {
            link_owner_if_unused();
            return;
        }
        try {
            (void)idle_timer_.schedule(pool_.worker(), deadline_after(pool_.config().idle_timeout_->value()), [this](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired && has_no_streams()) {
                    close();
                }
            });
        } catch (...) {
            close();
            return;
        }
        link_owner_if_unused();
    }

    void check(stream& item) {
        if (item.failure_) {
            std::rethrow_exception(item.failure_);
        }
        if (item.error_) {
            throw http_client_error(*item.error_, http_client_error_message(*item.error_));
        }
        if (item.response_.abandoned_) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
        }
        if (item.deadlines_.active_deadline().expired()) {
            if (input_packets_ == item.input_mark_) {
                close(std::make_error_code(std::errc::timed_out));
            }
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 operation timed out");
        }
        if (retired_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
        }
    }

    void check_connect_state(const operation_deadline& bound, const stop_token& stop, const bool* abandoned) {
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

    void schedule(stream& item) {
        item.timer_.schedule_with_retry(
            pool_.worker(),
            item.deadlines_,
            &item,
            +[](void* target) noexcept {
            auto& target_item = *static_cast<stream*>(target);
            // A stream timeout during which the QUIC connection received no
            // packets indicates a blackholed/dead peer; retire the connection
            // rather than returning it to the idle pool.
            if (target_item.owner_.input_packets_ == target_item.input_mark_) {
                target_item.owner_.close(std::make_error_code(std::errc::timed_out));
            } else {
                target_item.owner_.cancel(target_item, std::make_error_code(std::errc::timed_out));
            }
        },
            +[](void* target, std::exception_ptr failure) noexcept {
            auto& target_item = *static_cast<stream*>(target);
            target_item.owner_.fail_stream(target_item, std::move(failure), http3_error_code::request_cancelled);
        });
    }

    static void complete_websocket_tunnel(stream& item) noexcept {
        auto& response = item.response_;
        item.done_ = true;
        response.complete_ = true;
        auto& output = response.tunnel()->output_;
        output.ended_ = true;
        output.notify_chunk();
        output.space_.notify();
        response.body_signal_.notify();
    }

    static void fail_closed_stream(stream& item, http3_error_code error) noexcept {
        item.error_ = error == http3_error_code::message_error ? make_error_code(http_client_errc::protocol_error) : make_error_code(http_client_errc::io_error);
        if (auto* output = item.response_.output()) {
            output->stop();
        }
    }

    void reset_transport() noexcept {
        quic_.reset();
        tls_.reset();
        old_socket_.reset();
        socket_.reset();
    }

    void read_progress(stream& item) {
        if (item.done_) {
            item.deadlines_.on_receive_complete();
        } else {
            item.deadlines_.on_read_progress(item.response_.read_inactivity_suppressed());
        }
        schedule(item);
    }

    void reset_stream(stream& item, http3_error_code code = http3_error_code::request_cancelled) noexcept {
        const auto* ex = item.response_.exchange_control();
        if (!quic_ || !item.id_ || ex == nullptr || ex->connection_generation_ != generation_ || item.rejected_ || (item.early_ && early_rejected_) || std::exchange(item.reset_requested_, true)) {
            return;
        }
        quic_->reset_stream(*item.id_, code);
        writer_.notify();
    }

    void cancel(stream& item, error_code code, http3_error_code reset_code = http3_error_code::request_cancelled) noexcept {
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

    void fail_stream(stream& item, std::exception_ptr failure, http3_error_code reset_code) noexcept {
        item.failure_ = std::move(failure);
        reset_stream(item, reset_code);
        item.response_.request_informational_stop();
        changed_.notify();
        item.signal_.notify();
    }

    void release(http_client_response_state& response) noexcept {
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

    void submit_request_head(stream& item, const http_client_request_storage& request, std::string_view alt_used) {
        client_prepared_request_scratch scratch;
        const auto head = pool_.policy().prepare_request(request, item.response_, scratch, alt_used);
        auto& connection = quic_->http3();
        if (item.websocket_) {
            require_accepted(connection.submit_websocket_request_head(*item.id_, item.websocket_->negotiation_, head.scheme_, *head.authority_, head.target_, head.headers_, head.field_source_));
        } else {
            require_accepted(connection.submit_request_head(*item.id_, head));
        }
    }

    template <typename event_type>
    void consume_event(event_type& value) {
        auto* item = active_streams_.find(value.stream_id());
        if (!item || item->error_ || item->failure_) {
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

    void consume_stream_event(stream& item, http_stream_informational_head_event& value) {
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
            if (current == nullptr || &current->response_ != &response) {
                failure = {};
                return;
            }
            if (current->error_ || current->failure_) {
                failure = {};
            } else if (!failure && !current->retry_) {
                try {
                    self.read_progress(*current);
                } catch (...) {
                    failure = std::current_exception();
                }
            }
            if (failure) {
                self.fail_stream(*current, failure, http3_error_code::request_cancelled);
                if (auto* output = response.output()) {
                    output->stop();
                }
            } else {
                current->signal_.notify();
            }
        },
            });
        if (!item.failure_) {
            read_progress(item);
        }
    }

    void consume_stream_event(stream& item, http_stream_response_head_event& value) {
        if (item.retry_425_) {
            return;
        }
        auto& response = item.response_;
        const auto received_status = value.head().received_status();
        const auto semantic_status = received_status.status();
        if (received_status.value() == 425 && item.early_) {
            item.retry_425_ = true;
            return;
        }
        const bool stream_ended = value.stream_ended();
        const auto content_signal = value.request_content_signal();
        retain_http_client_binary_response_head(response, std::move(value).take_head());
        if (!response.connection_info_.reused_) {
            response.connection_info_.tls_duration_ = tls_duration_;
        }
        if (item.websocket_) {
            accept_extended_connect_websocket_response(*item.websocket_, semantic_status, response.headers_, stream_ended, "invalid HTTP/3 WebSocket handshake response");
        }
        const auto origin_target = item.origin_ ? std::optional(item.target_) : std::nullopt;
        publish_http_client_final_head(
            response,
            pool_.policy(),
            {
                .status_ = received_status,
                .protocol_version_ = http_protocol_version::http3,
                .request_content_signal_ = content_signal,
                .origin_target_ = origin_target,
                .opens_tunnel_ = response.tunnel() != nullptr && semantic_status.is_successful(),
            });
        if (auto* const tunnel = response.accepted_tunnel()) {
            const auto settings = quic_->http3().peer_settings();
            tunnel->http3_native_datagrams_ = settings && settings->h3_datagram_;
        }
        // Only accepted WebSockets clear the total request timeout; ordinary
        // CONNECT and CONNECT-UDP tunnels preserve request_timeout_ and switch
        // inactivity to tunnel.config_.idle_timeout_.
        item.deadlines_.on_final_head(response.accepted_tunnel() != nullptr, response.read_inactivity_suppressed());
        schedule(item);
    }

    void consume_stream_event(stream& item, http_stream_data_event& value) {
        auto& response = item.response_;
        const auto byte_count = value.bytes().size();
        auto credit = std::move(value).take_credit();
        pool_.wire_counters().received_ += byte_count;
        if (item.retry_425_) {
            return;
        }
        const auto& body_plan = response.response_body_plan_;
        const bool suppressed = body_plan && (body_plan->body_suppressed() || body_plan->content_semantics() != http_response_content_semantics::with_content);
        if (suppressed && !response.accepted_tunnel()) {
            read_progress(item);
            return;
        }
        switch (receive_multiplexed_client_data(response, item.deadlines_, value, std::move(credit), pool_.config().max_response_bytes_)) {
            case http_client_data_receive_status::too_large:
                throw http_client_error(make_error_code(http_client_errc::response_too_large), "HTTP/3 response exceeds byte budget");
            case http_client_data_receive_status::progress:
                read_progress(item);
                break;
            case http_client_data_receive_status::waiting_for_credit:
                schedule(item);
                break;
        }
    }

    void consume_stream_event(stream& item, http_stream_message_end_event& value) {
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

    void consume_stream_event(stream& item, const http_stream_tunnel_end_event&) {
        auto& response = item.response_;
        auto* const tunnel = response.accepted_tunnel();
        if (!tunnel) {
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "unexpected HTTP/3 tunnel end");
        }
        tunnel->receive_ended_ = true;
        if (item.websocket_ && item.write_stopped_ && item.stop_sending_error_ == http3_error_code::no_error) {
            complete_websocket_tunnel(item);
        } else if (tunnel->output_.ended_ || tunnel->output_.stopped_ || item.request_end_flushed_) {
            item.done_ = true;
        }
        item.deadlines_.on_receive_complete();
        schedule(item);
        response.body_signal_.notify();
    }

    void consume_stream_event(stream& item, const http3_transport_action_event& value) {
        auto& response = item.response_;
        if (value.origin() == http3_transport_action_origin::local) {
            if (!item.done_ && !item.retry_) {
                fail_closed_stream(item, value.error());
            }
        } else if (value.action() == http3_transport_action::stop_sending) {
            item.write_stopped_ = true;
            item.stop_sending_error_ = value.error();
            if (item.websocket_ && response.tunnel_receive_ended() && value.error() == http3_error_code::no_error) {
                complete_websocket_tunnel(item);
            } else if (auto* output = response.output(); output && (!item.request_end_submitted_ || value.error() != http3_error_code::no_error)) {
                output->stop();
            }
        } else if (!item.done_ && !item.retry_) {
            fail_closed_stream(item, value.error());
        }
    }

    void consume_stream_event(stream& item, const http_stream_request_unprocessed_event&) {
        item.rejected_ = true;
        auto& response = item.response_;
        if (response.head_ready_ || (!draining_ && response.has_output())) {
            fail_closed_stream(item, http3_error_code::request_rejected);
            return;
        }
        item.retry_ = true;
        item.error_.reset();
        if (auto* output = response.output()) {
            output->stop();
        }
    }

    void consume_stream_event(stream& item, const http_stream_closed_event& value) {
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
            complete_websocket_tunnel(item);
        } else if (!item.done_ && !item.retry_) {
            fail_closed_stream(item, code);
        } else if (auto* output = response.output(); output && item.done_ && (!item.request_end_flushed_ || failed)) {
            output->stop();
        }
    }

    void consume_stream_event(stream& item, http3_datagram_event& value) {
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

    void check_pending_fin_flushes() noexcept {
        if (fin_flush_head_ == nullptr || !quic_) {
            return;
        }
        for (auto* item = fin_flush_head_; item != nullptr;) {
            auto* const next = item->next_fin_flush_;
            if (!item->id_.has_value() || item->request_end_flushed_ || item->error_ || item->failure_ || item->retry_ || item->write_stopped_) {
                unlink_fin_flush(*item);
            } else if (!packet_pending_ && quic_->http3().output_flushed(*item->id_)) {
                item->request_end_flushed_ = true;
                unlink_fin_flush(*item);
                if (item->response_.tunnel_receive_ended()) {
                    item->done_ = true;
                    item->signal_.notify();
                }
            }
            item = next;
        }
    }

    void dispatch_http3_progress() noexcept {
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

    void consume_events() {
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
        if (unassigned_count_ != 0 && (!usable() || quic_->handshake_completed() || !quic_->http3_started() || quic_->http3().peer_settings().has_value() || active_streams_.size() < pool_.config().http3_.max_concurrent_streams_)) {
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

    void check_quic(http3_quic_status status) {
        if (status != http3_quic_status::accepted && status != http3_quic_status::would_block) {
            unlink_owner_idle();
            throw http_client_error(tls_ && SSL_get_verify_result(&tls_->native()) != X509_V_OK ? make_error_code(http_client_errc::tls_failed) : make_error_code(http_client_errc::io_error), "QUIC connection failed");
        }
    }

    void step_quic(http3_quic_status status) {
        consume_events();
        if (status == http3_quic_status::transport_error || status == http3_quic_status::application_error) {
            send_close_packet();
        }
        check_quic(status);
    }

    void send_close_packet() noexcept {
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

    task<void> receive(asio::ip::udp::socket& socket, asio::ip::udp::endpoint local, std::vector<std::byte>& bytes) {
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

    void arm_expiry() {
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

    task<void> write_packets() {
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

    // Stream-free QUIC + TLS + HTTP/3 session establishment shared by Happy
    // Eyeballs handshake candidates and direct/0-RTT connects.
    task<void> connect_handshake(std::string_view host, bool allow_early, const operation_deadline& connect_bound, const operation_deadline& acquire_bound, stop_token stop, const bool* abandoned = nullptr) {
        const auto slot = co_await connect_slots_.acquire({.timeout_ = acquire_bound.timeout(), .stop_token_ = stop});
        if (!slot.has_value()) {
            throw_http_client_wait_failure(slot.status(), "HTTP/3 connection admission");
        }
        struct lease final {
            pool_lease_scheduler& slots_;
            std::size_t slot_;
            ~lease() {
                slots_.release(slot_);
            }
        } held{connect_slots_, slot.value()};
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
        const auto has_active_streams = [this]() noexcept {
            bool found = false;
            active_streams_.for_each([&found](const stream& existing) noexcept {
                if (!existing.done_ && !existing.retry_) {
                    found = true;
                }
            });
            return found;
        };
        std::optional<http_client_cancellation_guard> stop_guard;
        if (stop.stoppable()) {
            stop_guard.emplace(pool_, this, +[](void* target) noexcept {
                static_cast<session*>(target)->changed_.notify();
            });
            stop_guard->arm(stop);
        }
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
        connecting_ = true;
        check_connect_state(connect_bound, stop, abandoned);
        worker_timer_registration timer;
        if (const auto deadline = connect_bound.deadline()) {
            (void)timer.schedule(pool_.worker(), *deadline, [this](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    close(std::make_error_code(std::errc::timed_out));
                }
            });
        }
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
            std::unique_ptr<SSL_SESSION, free_ticket> restored(SSL_SESSION_dup(ticket->session_.get()));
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
        attempt.completed_ = true;
    }

    task<void> flush_stream(stream& item) {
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

    task<bool> send_body(stream& item, std::string_view bytes) {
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

    task<bool> finish_upload(stream& item) {
        if (const auto* upload = item.response_.upload(); upload && !upload->trailers_.empty()) {
            const inline_http_header_views trailers(upload->trailers_);
            require_accepted(quic_->http3().finish_request(*item.id_, trailers.view()));
        } else {
            require_accepted(quic_->http3().finish_request(*item.id_));
        }
        item.request_end_submitted_ = true;
        link_fin_flush(item);
        co_await flush_stream(item);
        co_return true;
    }

    http_client_pool& pool_;
    http3_client_connection* owner_connection_{nullptr};
    http3_client_tls& shared_tls_;
    const http3_client_route& route_;
    std::size_t index_;
    pool_lease_scheduler connect_slots_;
    worker_signal changed_;
    worker_signal writer_;
    indexed_stream_table<http_stream_id, stream&> active_streams_;
    stream* unassigned_head_{nullptr};
    stream* unassigned_tail_{nullptr};
    std::size_t unassigned_count_{0};
    stream* fin_flush_head_{nullptr};
    stream* fin_flush_tail_{nullptr};
    std::string endpoint_host_;
    std::array<std::vector<std::byte>, 2> receive_buffers_;
    std::size_t active_receive_buffer_{0};
    std::optional<http3_quic_tls_session> tls_;
    std::optional<http3_quic_connection> quic_;
    std::unique_ptr<asio::ip::udp::socket> socket_;
    std::unique_ptr<asio::ip::udp::socket> old_socket_;
    asio::ip::udp::socket* sending_socket_{};
    asio::ip::udp::endpoint local_, old_local_, remote_;
    std::optional<asio::ip::udp::endpoint> connect_endpoint_;
    worker_signal* race_signal_{};
    std::vector<std::byte> packet_bytes_;
    std::vector<std::byte> close_packet_bytes_;
    std::exception_ptr failure_;
    std::optional<error_code> connect_error_;
    std::uint64_t generation_{};
    std::uint64_t connection_id_{};
    std::uint64_t input_packets_{0};
    ip_address peer_ip_{};
    std::size_t requests_{};
    std::chrono::steady_clock::time_point tls_started_at_;
    std::chrono::steady_clock::duration connect_duration_{}, tls_duration_{};
    bool packet_pending_{false};
    std::size_t io_tasks_{};
    std::size_t borrowed_operations_{};
    bool connecting_{false};
    bool open_{}, retired_{}, draining_{}, early_started_{}, early_rejected_{}, handshake_confirmed_{}, migrating_{};
    bool migration_cancelled_{};
    ngtcp2_tstamp armed_expiry_{UINT64_MAX};
    worker_timer_registration expiry_;
    worker_timer_registration idle_timer_;
};

class http3_client_connection::address_race final {
public:
    struct candidate final {
        std::unique_ptr<session> connection_{};
        bool running_{false};
    };

    address_race(http_client_pool& pool, http3_client_tls& shared_tls, const http3_client_route& route, std::size_t index) :
        pool_(pool),
        shared_tls_(shared_tls),
        route_(route),
        index_(index),
        resolver_(pool.worker()),
        selection_(1, pool.worker()),
        scheduler_(pool.worker()) {}

    void cancel(error_code reason) noexcept {
        if (!reason_) {
            reason_ = reason;
        }
        resolver_.cancel();
        if (retained_) {
            retained_->close(reason);
        }
        for (auto& entry : candidates_) {
            if (entry.connection_) {
                entry.connection_->close(reason);
            }
        }
        scheduler_.cancel();
    }

    void close_losers(std::optional<std::size_t> keep) noexcept {
        for (std::size_t index = 0; index != candidates_.size(); ++index) {
            if (index != keep && candidates_[index].connection_) {
                candidates_[index].connection_->close();
            }
        }
    }

    [[nodiscard]] bool pending(std::optional<std::size_t> keep = std::nullopt) const noexcept {
        for (std::size_t index = 0; index != candidates_.size(); ++index) {
            const auto& entry = candidates_[index];
            if (entry.running_ || (entry.connection_ && index != keep && entry.connection_->io_tasks_ != 0)) {
                return true;
            }
        }
        return false;
    }

    // Decoupled from application stream registration: dials QUIC/TLS directly.
    [[nodiscard]] task<void> run_candidate(std::size_t index, std::string_view host, operation_deadline bound, const bool* abandoned) {
        auto& entry = candidates_[index];
        auto& connection = *entry.connection_;
        try {
            co_await connection.connect_handshake(host, false, bound, bound, {}, abandoned);
            if (!reason_ && (abandoned == nullptr || !*abandoned)) {
                (void)scheduler_.state().try_win(index);
            }
        } catch (const std::bad_alloc&) {
            scheduler_.failure() = std::current_exception();
            cancel(make_error_code(http_client_errc::io_error));
        } catch (...) {
            last_failure_ = std::current_exception();
            scheduler_.state().advance_on_failure();
        }
        entry.running_ = false;
        scheduler_.signal().notify();
    }

    http_client_pool& pool_;
    http3_client_tls& shared_tls_;
    const http3_client_route& route_;
    std::size_t index_;
    dns_resolver resolver_;
    pool_lease_scheduler selection_;
    std::array<candidate, 2> candidates_;
    session* retained_{};
    std::optional<error_code> reason_;
    std::exception_ptr last_failure_;
    bool selecting_{false};
    bool retired_{false};
    happy_eyeballs_race_scheduler scheduler_;
};

namespace {
[[noreturn]] void rethrow_http3_selection_failure(std::exception_ptr failure) {
    try {
        std::rethrow_exception(std::move(failure));
    } catch (const http_client_error&) {
        throw;
    } catch (const std::system_error&) {
        throw http_client_error(make_error_code(http_client_errc::connect_failed), "HTTP/3 endpoint connection failed");
    }
}
}  // namespace

task<void> http3_client_connection::select_endpoint(bool allow_early, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& response) {
    auto& race = *race_;
    const std::string_view host = route_.host_;
    const auto port = route_.port_;
    const auto acquired = co_await race.selection_.acquire({.timeout_ = acquire_timeout.timeout(), .stop_token_ = stop});
    if (!acquired.has_value()) {
        throw_http_client_wait_failure(acquired.status(), "HTTP/3 endpoint selection");
    }
    struct selection_lease final {
        address_race& race_;
        std::size_t slot_;
        ~selection_lease() {
            race_.selecting_ = false;
            race_.selection_.release(slot_);
        }
    } lease{race, acquired.value()};
    if (race.retired_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client is retired");
    }
    if (response.abandoned_ || stop.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 endpoint selection cancelled");
    }
    if (session_ && session_->usable()) {
        co_return;
    }
    unlink_idle();
    if (session_ && session_->has_no_streams() && allow_early && race.pool_.config().http3_.enable_early_data_) {
        if (const auto* ticket = tls_.find(route_); ticket != nullptr && ticket->session_ && ticket->endpoint_) {
            session_->connect_endpoint_ = *ticket->endpoint_;
            co_return;
        }
    }
    const auto selection_started = std::chrono::steady_clock::now();
    race.selecting_ = true;
    race.reason_.reset();
    race.last_failure_ = nullptr;
    race.scheduler_.reset();
    const auto cancel_race = +[](void* target) noexcept {
        static_cast<address_race*>(target)->cancel(std::make_error_code(std::errc::operation_canceled));
    };
    http_client_response_cancellation cancellation(pool_, response, &race, cancel_race);
    cancellation.arm(stop);
    const auto bound = deadlines.connect_deadline().constrained_by(acquire_timeout.timeout());
    worker_timer_registration deadline_timer;
    if (const auto deadline = bound.deadline()) {
        (void)deadline_timer.schedule(race.pool_.worker(), *deadline, [&race](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                race.cancel(std::make_error_code(std::errc::timed_out));
            }
        });
    }
    std::unique_ptr<session> retained;
    std::exception_ptr failure;
    try {
        if (session_) {
            session_->race_signal_ = &race.scheduler_.signal();
            while (session_->open_ && !session_->has_no_streams() && !race.reason_ && !response.abandoned_) {
                co_await race.scheduler_.signal().wait();
            }
            if (race.reason_ || response.abandoned_ || stop.stop_requested()) {
                session_->race_signal_ = nullptr;
                throw http_client_error(race.retired_ ? make_error_code(http_client_errc::closing) : race.reason_.value_or(std::make_error_code(std::errc::operation_canceled)), "HTTP/3 endpoint selection stopped");
            }
            race.retained_ = session_.get();
            session_->close();
            while (session_->io_tasks_ != 0 || session_->borrowed_operations_ != 0) {
                co_await race.scheduler_.signal().wait();
            }
            session_->race_signal_ = nullptr;
            session_->reset_transport();
            session_->owner_connection_ = nullptr;
            retained = std::move(session_);
        }
        if (race.reason_) {
            throw http_client_error(*race.reason_, "HTTP/3 endpoint selection stopped");
        }
        auto resolved = co_await race.pool_.resolve_addresses(host, port_number(port), race.resolver_, bound);
        if (race.reason_) {
            throw http_client_error(*race.reason_, "HTTP/3 resolution stopped");
        }
        if (resolved.error_ || (!resolved.literal_ && resolved.addresses_.empty())) {
            if (bound.expired() || resolved.error_ == asio::error::timed_out) {
                throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 DNS resolution timed out");
            }
            if (!race.pool_.worker().accepting() && resolved.error_ == asio::error::operation_aborted) {
                throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client is closing");
            }
            if (resolved.error_ == asio::error::no_buffer_space) {
                throw http_client_error(make_error_code(http_client_errc::queue_full), "HTTP/3 DNS resolution queue full");
            }
            throw http_client_error(make_error_code(http_client_errc::resolve_failed), "HTTP/3 DNS resolution failed");
        }

        std::optional<happy_eyeballs_endpoint_sequence> sequence;
        if (resolved.literal_) {
            sequence.emplace(*resolved.literal_);
        } else {
            sequence.emplace(resolved.addresses_);
        }

        struct http3_race_adapter final {
            address_race& race_;
            happy_eyeballs_endpoint_sequence& sequence_;
            std::unique_ptr<session>& retained_;
            std::string_view host_;
            const operation_deadline& bound_;
            const stop_token& stop_;
            http_client_response_state& response_;

            [[nodiscard]] happy_eyeballs_launch_status launch_next() {
                if (sequence_.empty()) {
                    return happy_eyeballs_launch_status::exhausted;
                }
                const auto target = *sequence_.peek();
                const asio::ip::udp::endpoint udp_endpoint(target.address(), target.port());
                for (std::size_t index = 0; index != race_.candidates_.size(); ++index) {
                    auto& entry = race_.candidates_[index];
                    if (entry.running_ || (entry.connection_ && entry.connection_->io_tasks_ != 0)) {
                        continue;
                    }
                    if (entry.connection_) {
                        entry.connection_->race_signal_ = nullptr;
                        entry.connection_.reset();
                    }
                    if (retained_ && (!retained_->connect_endpoint_ || *retained_->connect_endpoint_ == udp_endpoint)) {
                        race_.retained_ = nullptr;
                        entry.connection_ = std::move(retained_);
                    } else {
                        entry.connection_ = std::make_unique<session>(race_.pool_, nullptr, race_.shared_tls_, race_.route_, race_.index_);
                    }
                    entry.connection_->connect_endpoint_ = udp_endpoint;
                    entry.connection_->race_signal_ = &race_.scheduler_.signal();
                    std::size_t live = 0;
                    for (const auto& other : race_.candidates_) {
                        live += other.running_;
                    }
                    const auto candidate_bound = sequence_.wave_deadline(bound_, live, race_.candidates_.size());
                    entry.running_ = true;
                    try {
                        race_.pool_.tasks().spawn(race_.run_candidate(index, host_, candidate_bound, &response_.abandoned_));
                    } catch (...) {
                        entry.running_ = false;
                        entry.connection_->close();
                        throw;
                    }
                    (void)sequence_.take_next();
                    return sequence_.empty() ? happy_eyeballs_launch_status::launched_last : happy_eyeballs_launch_status::launched_more;
                }
                return happy_eyeballs_launch_status::slots_full;
            }
            [[nodiscard]] bool has_more() const noexcept {
                return !sequence_.empty();
            }
            [[nodiscard]] bool has_pending(std::optional<std::size_t> keep) const noexcept {
                return race_.pending(keep);
            }
            void close_losers(std::optional<std::size_t> keep) noexcept {
                race_.close_losers(keep);
            }
            [[nodiscard]] bool external_cancelled() const noexcept {
                return race_.reason_.has_value() || race_.retired_ || response_.abandoned_ || stop_.stop_requested();
            }
            void on_external_cancel() noexcept {
                race_.cancel(race_.retired_ ? make_error_code(http_client_errc::closing) : std::make_error_code(std::errc::operation_canceled));
            }
        } adapter{race, *sequence, retained, host, bound, stop, response};

        auto race_state = race.scheduler_.state();
        co_await race_state.run(adapter);
    } catch (...) {
        failure = std::current_exception();
        race.scheduler_.winner().reset();
    }
    race.scheduler_.cancel_delay();
    deadline_timer.cancel();
    race.retained_ = nullptr;
    const auto winner = race.scheduler_.winner();
    for (std::size_t index = 0; index != race.candidates_.size(); ++index) {
        auto& entry = race.candidates_[index];
        if (entry.connection_) {
            entry.connection_->race_signal_ = nullptr;
        }
        if (index == winner) {
            session_ = std::move(entry.connection_);
            session_->owner_connection_ = this;
            session_->connect_duration_ = (std::max)(std::chrono::steady_clock::duration{}, std::chrono::steady_clock::now() - selection_started - session_->tls_duration_);
        } else {
            entry.connection_.reset();
        }
    }
    race.scheduler_.winner().reset();
    const auto restore_retained = [&]() noexcept {
        if (!session_ && retained) {
            retained->owner_connection_ = this;
            session_ = std::move(retained);
        }
    };
    if (race.scheduler_.failure()) {
        restore_retained();
        rethrow_http3_selection_failure(race.scheduler_.failure());
    }
    if (race.reason_ || race.retired_ || response.abandoned_ || stop.stop_requested()) {
        restore_retained();
        throw http_client_error(race.retired_ ? make_error_code(http_client_errc::closing) : race.reason_.value_or(std::make_error_code(std::errc::operation_canceled)), "HTTP/3 endpoint selection stopped");
    }
    if (failure) {
        restore_retained();
        rethrow_http3_selection_failure(std::move(failure));
    }
    if (!session_) {
        restore_retained();
        if (race.last_failure_) {
            rethrow_http3_selection_failure(race.last_failure_);
        }
        throw http_client_error(make_error_code(http_client_errc::connect_failed), "no HTTP/3 endpoint completed its handshake");
    }
}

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

bool http3_client_connection::idle() const noexcept {
    return !race_->selecting_ && session_ && session_->usable() && session_->has_no_streams() && !session_->migrating_;
}

void http3_client_connection::on_idle_if_unused() noexcept {
    if (users_ == 0 && idle()) {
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
    for (auto* item = session_->unassigned_head_; item != nullptr; item = item->next_unassigned_) {
        if (item->response_.tunnel()) {
            session_->cancel(*item, make_error_code(http_client_errc::closing));
        }
    }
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
    if (!session_) {
        return race_->pool_.config().http3_.max_concurrent_streams_;
    }
    const auto& self = *session_;
    const auto active_count = self.total_stream_count();
    return !self.retired_ && (!self.open_ || self.usable()) ? self.pool_.config().http3_.max_concurrent_streams_ - (std::min)(active_count, self.pool_.config().http3_.max_concurrent_streams_) : 0;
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
        response.data_credit_.reset();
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
    response.transport_ = http_client_response_transport::http3;
    ex.connection_index_ = self.index_;
    ex.connection_serial_ = serial_;
    response.request_method_ = classify_http_method(request.method());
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
            co_await self.connect_handshake(host, may_send_early, connect_bound, acquire_timeout, stop, &response.abandoned_);
        }
    } catch (...) {
        if (can_fallback_from_http3(std::current_exception(), fallback, stop, response, initial_deadlines.total_deadline(), self.retired_)) {
            response.transport_ = http_client_response_transport::unassigned;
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
        while (!self.quic_->handshake_completed() && (!may_send_early || attempt != 0 || self.early_rejected_)) {
            self.check(item);
            co_await item.signal_.wait();
        }
        while (!self.quic_->http3_started()) {
            self.check(item);
            self.check_quic(self.quic_->start_http3());
            self.writer_.notify();
            if (!self.quic_->http3_started()) {
                co_await item.signal_.wait();
            }
        }
        if (request.is_tunnel() && !request.tunnel_protocol().empty()) {
            while (!self.quic_->http3().peer_settings()) {
                self.check(item);
                co_await item.signal_.wait();
            }
            if (!self.quic_->http3().peer_settings()->enable_connect_protocol_) {
                throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "peer disabled extended CONNECT");
            }
        }
        for (;;) {
            self.check(item);
            if (attempt_acquire.expired()) {
                throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 stream admission timed out");
            }
            if (!self.usable()) {
                if (attempt == 0) {
                    item.retry_ = true;
                    break;
                }
                throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 session is draining");
            }
            if (self.active_streams_.size() < self.pool_.config().http3_.max_concurrent_streams_) {
                if (auto id = self.quic_->open_request_stream()) {
                    self.bind_stream_id(item, *id);
                    break;
                }
            }
            co_await item.signal_.wait();
        }
        if (!item.retry_) {
            ex.stream_id_ = *item.id_;
            const bool reused = self.requests_++ != 0;
            self.capture_connection_info(response, reused);
            item.early_ = !self.quic_->handshake_completed();
            item.deadlines_.begin_exchange(false);
            self.schedule(item);
            try {
                self.submit_request_head(item, request, alt_used);
                response.request_written_ = true;
                response.note_alt_svc_request_start();
                co_await self.flush_stream(item);
                if (!request.body().empty()) {
                    if (co_await self.send_body(item, request.body()) && !item.retry_ && !item.write_stopped_) {
                        require_accepted(self.quic_->http3().finish_request(*item.id_));
                        item.request_end_submitted_ = true;
                        self.link_fin_flush(item);
                        co_await self.flush_stream(item);
                    }
                }
                if (!response.head_ready_) {
                    self.read_progress(item);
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
                        self.quic_->reset_send_stream(*item.id_, http3_error_code::no_error);
                        self.writer_.notify();
                    }
                    if (response.tunnel_receive_ended() && (output->ended_ || output->stopped_)) {
                        item.done_ = true;
                    }
                }
                while (response.informational_active() || (!item.done_ && !item.retry_)) {
                    self.check(item);
                    co_await item.signal_.wait();
                }
                self.check(item);
            } catch (...) {
                self.reset_stream(item);
                throw;
            }
        }
        if (!item.retry_) {
            co_return true;
        }
        if (self.usable()) {
            if ((!may_send_early && !item.rejected_) || attempt != 0 || (item.id_.has_value() && response.has_output())) {
                throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 early request replay exhausted");
            }
        } else if (attempt != 0 || (item.id_.has_value() && response.has_output())) {
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 request was not processed by the server (GOAWAY)");
        }
        self.reset_stream(item);
        self.release_stream_id(item);
        item.done_ = false;
        item.retry_ = false;
        item.retry_425_ = false;
        item.rejected_ = false;
        item.reset_requested_ = false;
        item.write_stopped_ = false;
        item.request_end_submitted_ = false;
        item.request_end_flushed_ = false;
        item.stop_sending_error_.reset();
        item.error_.reset();
        response.reset_for_retry();
        self.release(response);
        response.discard_response_body();
        if (!self.usable()) {
            client_exchange_deadline_tracker retry_deadlines = initial_deadlines;
            const auto retry_acquire = retry_deadlines.begin_acquire();
            const auto connect_bound = retry_deadlines.connect_deadline().constrained_by(retry_acquire.timeout());
            co_await self.connect_handshake(host, false, connect_bound, retry_acquire, stop, &response.abandoned_);
            ex.connection_generation_ = self.generation_;
            self.capture_connection_info(response, false);
        }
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
            if (self.input_packets_ == item->input_mark_) {
                self.close(std::make_error_code(std::errc::timed_out));
            } else {
                self.cancel(*item, std::make_error_code(std::errc::timed_out));
            }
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
    if (item == nullptr || &item->response_ != &response || item->error_ || item->failure_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 response connection is retired");
    }
    require_accepted(self.quic_->http3().submit_priority_update(*item->id_, {.urgency_ = priority.urgency_, .incremental_ = priority.incremental_}));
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
