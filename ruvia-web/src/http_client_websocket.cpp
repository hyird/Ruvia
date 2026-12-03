#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/cancellation_signal.hpp>

#include "connection_scanner.h"
#include "http_client_pool.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "inline_storage.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/crypto.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_status.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_connection.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport_stream_end.h"
#include "websocket_session.h"

namespace ruvia::detail {

http_client_websocket_handshake::http_client_websocket_handshake(websocket_client_negotiation_config_view config) :
    negotiation_(config) {
    std::array<std::byte, 16> nonce{};
    if (!fill_random_bytes(nonce)) {
        throw std::runtime_error("failed to generate WebSocket handshake key");
    }
    (void)base64_encode(key_, nonce);
}

void accept_extended_connect_websocket_response(http_client_websocket_handshake& websocket, http_status_code status, std::span<const http_header> headers, bool stream_ended, std::string_view error_message) {
    if (!status.is_successful() || stream_ended) {
        throw http_client_error(make_error_code(http_client_errc::handshake_rejected), error_message, status);
    }
    const auto negotiated = websocket.negotiation_.validate_fields(headers);
    const auto* selected = std::get_if<websocket_client_negotiation_result_view>(&negotiated);
    if (selected == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::handshake_rejected), error_message, status);
    }
    websocket.selected_subprotocol_.assign(selected->selected_subprotocol_);
    websocket.compression_ = selected->compression_;
}

// Only adapts tunnel I/O. All WebSocket framing, lanes, control traffic,
// interruption and close policy live in websocket_session_connection.
class http_client_websocket_transport final {
public:
    http_client_websocket_transport(http_client_tunnel tunnel, std::int64_t& last_active_ms) :
        tunnel_(std::move(tunnel)),
        response_(*tunnel_.response_.state_),
        last_active_ms_(last_active_ms) {}

    template <typename check_type>
    task<bool> read_more(http_io_buffer& bytes, check_type check, asio::cancellation_slot slot) {
        struct cancellation_reset final {
            asio::cancellation_slot slot_;
            ~cancellation_reset() {
                if (slot_.is_connected()) {
                    slot_.clear();
                }
            }
        } reset{slot};
        if (slot.is_connected()) {
            slot.assign([this](asio::cancellation_type) {
                response_.body_signal_.notify();
            });
        }
        while (response_.offset_ == response_.buffered_.size() && response_.pending_.empty() && !response_.receive_complete() && !response_.failure_ && !response_.pool_closed_ && !response_.abandoned_) {
            check();
            co_await response_.body_signal_.wait();
        }
        check();
        try {
            response_.release_consumed_body_prefix();
            response_.promote_pending_body();
            if (response_.offset_ == response_.buffered_.size()) {
                response_.rethrow_response_failure();
                if (response_.pool_closed_) {
                    throw http_client_error(make_error_code(http_client_errc::closing), "HTTP response body read failed", std::nullopt, response_.connection_info_.id_ != 0 ? &response_.connection_info_ : nullptr, response_.request_written_);
                }
                response_.discard_response_body();
                co_return false;
            }
            const auto unread = std::string_view(response_.buffered_).substr(response_.offset_);
            bytes.append(unread);
            response_.offset_ = response_.buffered_.size();
            response_.consumed_body_bytes_ = saturating_add(response_.consumed_body_bytes_, static_cast<std::uint64_t>(unread.size()));
            response_.release_consumed_body_prefix();
            co_return true;
        } catch (const http_client_error& error) {
            throw inbound_transport_error(transport_error(error), "WebSocket tunnel read");
        }
    }
    task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) {
        try {
            if (!bytes.empty()) {
                auto& output = response_.tunnel_->output_;
                const auto require_open = [&] {
                    if (!response_.tunnel_ || response_.pool_ == nullptr || output.stopped_ || output.end_requested_ || output.ended_ || !response_.tunnel_->accepted_ || response_.abandoned_ || response_.failure_ || response_.pool_closed_) {
                        if (response_.failure_) {
                            std::rethrow_exception(response_.failure_);
                        }
                        if (response_.pool_closed_) {
                            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client tunnel failed");
                        }
                        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP client tunnel output stopped");
                    }
                };
                require_open();
                auto lane = claim_operation_lane(output.operation_active_, "HTTP client output operation is already active");
                struct borrowed_reset final {
                    http_client_output_queue& output_;
                    ~borrowed_reset() {
                        output_.borrowed_chunk_.reset();
                    }
                };
                const auto max_chunk = response_.tunnel_->config_.max_chunk_bytes_;
                while (!bytes.empty()) {
                    require_open();
                    if (output.chunk_ready_) {
                        throw std::logic_error("HTTP client output queue still owns a chunk");
                    }
                    const auto chunk = bytes.substr(0, max_chunk);
                    output.borrowed_chunk_ = chunk;
                    output.chunk_ready_ = true;
                    const borrowed_reset guard{output};
                    output.notify_chunk();
                    while (output.chunk_ready_ && (!output.stopped_ || output.chunk_in_flight_)) {
                        co_await output.space_.wait();
                    }
                    if (output.chunk_ready_) {
                        require_open();
                    }
                    last_active_ms_ = steady_stamp_ms();
                    bytes.remove_prefix(chunk.size());
                }
            }
            if (end == http_stream_end::end) {
                co_await tunnel_.stream().finish();
            }
            co_return std::error_code{};
        } catch (const http_client_error& error) {
            co_return transport_error(error);
        }
    }
    void on_eof_before_close() const {
        throw http_client_error(make_error_code(http_client_errc::websocket_eof_before_close), "WebSocket EOF before Close");
    }
    void abort() noexcept {
        response_.tunnel_->stream_.abort();
        response_.body_signal_.notify();
    }
    http_client_response_state& response() noexcept {
        return response_;
    }

private:
    static std::error_code transport_error(const http_client_error& error) noexcept {
        if (error.code() == std::errc::timed_out) {
            return std::make_error_code(std::errc::timed_out);
        }
        if (error.code() == std::errc::operation_canceled) {
            return std::make_error_code(std::errc::operation_canceled);
        }
        return std::make_error_code(std::errc::io_error);
    }
    http_client_tunnel tunnel_;
    http_client_response_state& response_;
    std::int64_t& last_active_ms_;
};

class client_websocket_session final : public std::enable_shared_from_this<client_websocket_session> {
public:
    client_websocket_session(http_client_pool& pool, http_client_tunnel tunnel, http_client_websocket_handshake&& handshake, websocket_client_deflate_offer deflate, websocket_lifecycle_options lifecycle, std::size_t message_limit) :
        client_websocket_session(pool, std::move(tunnel), std::move(handshake), deflate, normalize_websocket_lifecycle_options(lifecycle), message_limit, normalized_lifecycle_tag{}) {}
    static void retire(void* target) noexcept {
        auto& self = *static_cast<client_websocket_session*>(target);
        self.retiring_ = true;
        self.retire_signal_.notify();
    }
    static task<void> run(std::shared_ptr<client_websocket_session> self, stop_token pool_stop) {
        auto stop_registration = pool_stop.register_callback([self = self.get()] {
            self->retire_signal_.notify();
        });
        auto& response = self->connection_.transport().response();
        while (!self->retiring_ && !response.pool_closed_ && !pool_stop.stop_requested()) {
            co_await self->retire_signal_.wait();
        }
        stop_registration.reset();
        self->stop_liveness_timer();
        co_await self->connection_.detach_and_drain_writes();
        if (const auto failure = self->connection_.take_background_failure()) {
            report_unhandled_failure("WebSocket client session", failure);
        }
    }

private:
    struct normalized_lifecycle_tag final {};

    client_websocket_session(http_client_pool& pool, http_client_tunnel tunnel, http_client_websocket_handshake&& handshake, websocket_client_deflate_offer deflate, websocket_lifecycle_options lifecycle, std::size_t message_limit, normalized_lifecycle_tag) :
        worker_(pool.worker()),
        retire_signal_(worker_),
        check_interval_(liveness_check_interval(lifecycle)),
        connection_(http_client_websocket_transport(std::move(tunnel), last_active_ms_), worker_, websocket_liveness_binding::external_clock(last_active_ms_), lifecycle, protocol_byte_limit::limited(message_limit), {}, {.compression_ = handshake.compression_, .role_ = websocket_connection_role::client, .mask_key_generator_ = &mask_key, .deflater_ = deflate.deflater_}, std::move(handshake.selected_subprotocol_)) {
        arm_liveness_timer();
    }

    static std::optional<std::chrono::milliseconds> liveness_check_interval(const websocket_lifecycle_options& lifecycle) noexcept {
        bool any = false;
        auto interval = std::chrono::milliseconds(1000);
        const auto tighten = [&](const std::optional<timeout_duration>& timeout) {
            if (timeout) {
                any = true;
                interval = std::min(interval, std::max(std::chrono::milliseconds(1), timeout->value() / 2));
            }
        };
        tighten(lifecycle.heartbeat_.ping_interval_);
        tighten(lifecycle.heartbeat_.pong_timeout_);
        tighten(lifecycle.close_handshake_timeout_);
        tighten(lifecycle.idle_timeout_);
        tighten(lifecycle.message_completion_timeout_);
        return any ? std::optional(interval) : std::nullopt;
    }
    void arm_liveness_timer() noexcept {
        if (liveness_stopped_ || !check_interval_.has_value() || !connection_.liveness_active()) {
            return;
        }
        try {
            (void)liveness_timer_.schedule(worker_, std::chrono::steady_clock::now() + *check_interval_, [this](worker_timer_status outcome) noexcept {
                if (outcome != worker_timer_status::expired || liveness_stopped_) {
                    return;
                }
                connection_.heartbeat_tick(steady_now_ms());
                arm_liveness_timer();
            });
        } catch (...) {
            connection_.abort();
        }
    }
    void stop_liveness_timer() noexcept {
        liveness_stopped_ = true;
        liveness_timer_.cancel();
    }
    static bool mask_key(void*, websocket_mask_key_type& key) noexcept {
        return fill_random_bytes(key);
    }
    worker_ref worker_;
    worker_signal retire_signal_;
    std::int64_t last_active_ms_{steady_stamp_ms()};
    std::optional<std::chrono::milliseconds> check_interval_;
    bool liveness_stopped_{false};
    bool retiring_{false};

public:
    websocket_session_connection<http_client_websocket_transport> connection_;

private:
    // Declared last so destruction cancels any pending liveness timer before
    // connection_ and last_active_ms_ begin teardown.
    worker_timer_registration liveness_timer_;
};

}  // namespace ruvia::detail

namespace ruvia {

http_client_websocket_request::http_client_websocket_request(const http_client_ref& client, std::string_view path) :
    client_(client),
    path_(path),
    headers_(),
    subprotocols_() {
    require_worker();
    if (!is_valid_http_origin_form_target(path_, client_.pool_->config().request_target_policy_)) {
        throw std::invalid_argument("WebSocket path must use origin-form");
    }
}
void http_client_websocket_request::require_worker() const {
    client_.registration_.require_active();
    if (!client_.pool_->worker().is_current()) {
        throw std::logic_error("WebSocket builder used outside its worker");
    }
}
http_client_websocket_request& http_client_websocket_request::header(std::string_view name, std::string_view value) & {
    require_worker();
    headers_.emplace_back(name, value);
    return *this;
}
http_client_websocket_request& http_client_websocket_request::headers(argument_list<http_header_view> fields) & {
    require_worker();
    const auto field_span = fields.span();
    const auto old_size = headers_.size();
    headers_.reserve(old_size + field_span.size());
    try {
        for (const auto& field : field_span) {
            headers_.emplace_back(field.name(), field.value());
        }
    } catch (...) {
        while (headers_.size() > old_size) {
            headers_.pop_back();
        }
        throw;
    }
    return *this;
}
http_client_websocket_request& http_client_websocket_request::subprotocol(std::string_view value) & {
    require_worker();
    subprotocols_.emplace_back(value);
    return *this;
}
http_client_websocket_request& http_client_websocket_request::deflate(websocket_client_deflate_offer offer) & {
    require_worker();
    deflate_ = offer;
    return *this;
}
http_client_websocket_request& http_client_websocket_request::lifecycle(websocket_lifecycle_options options) & {
    require_worker();
    lifecycle_ = detail::normalize_websocket_lifecycle_options(options);
    return *this;
}
http_client_websocket_request& http_client_websocket_request::max_message_bytes(std::size_t limit) & {
    require_worker();
    if (limit == 0) {
        throw std::invalid_argument("WebSocket message limit must be greater than zero");
    }
    max_message_bytes_ = limit;
    return *this;
}
http_client_websocket_request& http_client_websocket_request::configure(http_client_request_options options) & {
    require_worker();
    detail::validate_http_client_request_options(options);
    request_options_ = std::move(options);
    return *this;
}
scoped_task<websocket> http_client_websocket_request::connect() && {
    require_worker();
    return client_.registration_.attach(connect_owned(std::move(*this)));
}
task<websocket> http_client_websocket_request::connect_owned(http_client_websocket_request request) {
    request.client_.registration_.require_active();
    const auto timeouts = request.request_options_.timeouts_;
    auto& pool = *request.client_.pool_;
    std::shared_ptr<detail::http_client_websocket_handshake> handshake;
    std::optional<detail::http_client_request_storage> stored;
    {
        const detail::inline_http_header_views headers(request.headers_);
        validate_websocket_client_handshake_headers(headers.view());
        std::vector<std::string_view> protocols;
        protocols.reserve(request.subprotocols_.size());
        for (const auto& protocol : request.subprotocols_) {
            protocols.emplace_back(protocol);
        }
        handshake = std::make_shared<detail::http_client_websocket_handshake>(websocket_client_negotiation_config_view{.subprotocols_ = std::span<const std::string_view>(protocols), .deflate_ = request.deflate_});
        stored.emplace(std::string("GET"), std::move(request.path_), std::move(request.headers_));
        stored->informational_ = detail::share_http_client_informational(std::move(request.request_options_.informational_));
        stored->options_ = std::move(request.request_options_);
        stored->pool_owner_ = request.client_.pool_owner_;
        stored->set_host_stop(request.client_.host_stop_token_);
        stored->set_tunnel(pool.config().authority_, "websocket");
        stored->set_websocket(handshake);
    }
    std::vector<std::string>(request.subprotocols_.get_allocator()).swap(request.subprotocols_);
    // The opening deadline covers admission, transport establishment and every
    // handshake byte, but must not become the established tunnel's lifetime.
    // After opening, user cancellation belongs to each operation's snapshot.
    stop_source opening_stop;
    auto user_stop = request.client_.options_.stop_token_.register_callback([&opening_stop] {
        opening_stop.request_stop();
    });
    bool opening_expired = false;
    worker_timer_registration opening_timer;
    const auto connect_timeout = detail::constrain_http_client_timeout(pool.config().connect_timeout_, timeouts.connect_);
    if (connect_timeout) {
        (void)opening_timer.schedule(pool.worker(), deadline_after(connect_timeout->value()), [&opening_stop, &opening_expired](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                opening_expired = true;
                opening_stop.request_stop();
            }
        });
    }
    auto opening_options = request.client_.options_;
    opening_options.stop_token_ = opening_stop.token();
    std::optional<http_client_tunnel_result> opened;
    try {
        opened.emplace(co_await pool.open_tunnel(std::move(*stored), {}, std::move(opening_options)));
    } catch (...) {
        opening_timer.cancel();
        if (opening_expired) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "WebSocket opening handshake timed out");
        }
        throw;
    }
    opening_timer.cancel();
    user_stop.reset();
    if (opening_expired) {
        throw http_client_error(std::make_error_code(std::errc::timed_out), "WebSocket opening handshake timed out");
    }
    auto* tunnel = opened->tunnel();
    if (!tunnel) {
        throw http_client_error(make_error_code(http_client_errc::handshake_rejected), "WebSocket handshake rejected", opened->response()->status());
    }
    auto owner = std::make_shared<detail::client_websocket_session>(pool, std::move(*tunnel), std::move(*handshake), request.deflate_, request.lifecycle_, request.max_message_bytes_);
    auto result = detail::make_websocket_facade(owner->connection_);
    pool.tasks().spawn(detail::client_websocket_session::run(owner, pool.pool_stop_token()));
    result.state_->owner_ = owner;
    result.state_->retire_ = &detail::client_websocket_session::retire;
    result.state_->defaults_ = request.client_.options_;
    result.state_->read_timeout_ = detail::constrain_http_client_timeout(pool.config().read_timeout_, timeouts.read_);
    co_return result;
}
http_client_websocket_request http_client_ref::websocket(std::string_view path) const {
    registration_.require_active();
    return http_client_websocket_request(*this, path);
}

}  // namespace ruvia
