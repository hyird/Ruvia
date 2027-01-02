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
#include <asio/ip/tcp.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "context/inline_storage.h"
#include "realtime/websocket_runtime.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/capability_scope.h"
#include "ruvia/checked_integer.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_status.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_channel.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_scanner.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "transport/duplex_byte_transport.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {
namespace {

template <typename predicate>
[[nodiscard]] bool any_endpoint(const dns_resolve_result& result, predicate matches) noexcept {
    if (result.literal_) {
        return matches(*result.literal_);
    }
    return std::ranges::any_of(result.addresses_, [&matches](const auto& entry) {
        return matches(entry.endpoint());
    });
}

// RFC 6455 §4.1 step 2 (EID 3473). Reserve all possible Happy Eyeballs
// destinations together; opposite DNS order cannot deadlock two openings.
[[nodiscard]] client_websocket_opening* earlier_opening(const client_websocket_opening& opening) noexcept {
    for (auto* prior = opening.link_.previous(); prior; prior = prior->link_.previous()) {
        if (any_endpoint(opening.endpoints_, [prior](const asio::ip::tcp::endpoint& a) {
            return any_endpoint(prior->endpoints_, [&a](const asio::ip::tcp::endpoint& b) {
                return a.port() == b.port() && to_ip_address(a.address()).normalized_ipv4() == to_ip_address(b.address()).normalized_ipv4();
            });
        })) {
            return prior;
        }
    }
    return nullptr;
}

}  // namespace

task<void> http_client_pool::acquire_websocket_opening(client_websocket_opening& opening, const dns_resolve_result& endpoints, const client_request_execution& execution) {
    require_open();
    opening.endpoints_ = endpoints;
    worker_limits_->websocket_openings_.push_back(opening);
    opening.blocked_by_ = earlier_opening(opening);
    if (opening.blocked_by_) {
        auto [ready, wake] = [this] {
            try {
                return make_worker_oneshot<void>(worker_);
            } catch (const std::runtime_error&) {
                // Shutdown can close worker registration before the pool's
                // own stop notification reaches this worker.
                throw_http_client_wait_failure(wait_status::worker_stopping, "WebSocket opening");
            }
        }();
        opening.ready_ = std::move(wake);
        const linked_operation_options linked({.timeout_ = execution.deadlines_.active_deadline().timeout(), .stop_token_ = execution.stop_}, pool_stop_token());
        const auto outcome = co_await std::move(ready).receive(linked.options());
        require_open();
        if (!outcome.has_value()) {
            throw_http_client_wait_failure(outcome.status(), "WebSocket opening");
        }
    }
    if (execution.stop_.stop_requested() || execution.response_.flags_.abandoned_) {
        throw_http_client_wait_failure(wait_status::cancelled, "WebSocket opening");
    }
    if (execution.deadlines_.active_deadline().expired()) {
        throw_http_client_wait_failure(wait_status::timed_out, "WebSocket opening");
    }
}

void http_client_pool::release_websocket_opening(client_websocket_opening& opening) noexcept {
    auto* next = opening.link_.next();
    if (!worker_limits_->websocket_openings_.remove(opening)) {
        return;
    }
    opening.endpoints_ = {};
    opening.blocked_by_ = nullptr;
    for (; next; next = next->link_.next()) {
        if (next->blocked_by_ == &opening) {
            next->blocked_by_ = earlier_opening(*next);
            if (!next->blocked_by_) {
                (void)std::move(next->ready_).send();
            }
        }
    }
}

http_client_websocket_handshake::http_client_websocket_handshake(websocket_client_negotiation_config_view config) :
    negotiation_(config) {
    std::array<std::byte, 16> nonce{};
    if (!fill_random_bytes(nonce)) {
        throw std::runtime_error("failed to generate WebSocket handshake key");
    }
    (void)base64_encode(key_, nonce);
}

void accept_extended_connect_websocket_response(http_client_websocket_handshake& websocket, http_status_code status, const http_header_block& headers, bool stream_ended, std::string_view error_message) {
    if (!status.is_successful() || stream_ended) {
        throw client_failure_exception(make_error_code(http_client_errc::handshake_rejected), error_message, status);
    }
    const auto negotiated = websocket.negotiation_.validate_fields(headers);
    if (!negotiated) {
        throw client_failure_exception(make_error_code(http_client_errc::handshake_rejected), error_message, status);
    }
    websocket.selected_subprotocol_.assign(negotiated->selected_subprotocol_);
    websocket.compression_ = negotiated->compression_;
}

// Only adapts tunnel I/O. All WebSocket framing, lanes, control traffic,
// interruption and close policy live in the websocket_runtime above it.
class http_client_websocket_transport final {
public:
    // Every write_bytes() call leaves as its own tunnel chunk: copying the
    // payload sends a frame as one chunk instead of header and payload apart.
    static constexpr duplex_write_borrow_policy write_borrow_policy = duplex_write_borrow_policy::never;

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
        while (!response_.has_available_body_bytes() && !response_.receive_complete() && !response_.failure_ && !response_.flags_.pool_closed_ && !response_.flags_.abandoned_) {
            check();
            co_await response_.body_signal_.wait();
        }
        check();
        try {
            if (response_.drain_available(bytes)) {
                co_return true;
            }
            response_.rethrow_response_failure();
            if (response_.flags_.pool_closed_) {
                throw response_.make_response_error(make_error_code(http_client_errc::closing), "HTTP response body read failed");
            }
            response_.discard_response_body();
            co_return false;
        } catch (const client_failure_exception& error) {
            throw inbound_transport_error(transport_error(error.code()), "WebSocket tunnel read");
        }
    }
    task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) {
        try {
            if (!bytes.empty()) {
                auto& tunnel = *response_.tunnel();
                auto& output = tunnel.output_;
                const auto require_open = [&] {
                    if (response_.pool_ == nullptr || output.stopped_ || output.end_requested_ || output.ended_ || !tunnel.accepted_ || response_.flags_.abandoned_ || response_.failure_ || response_.flags_.pool_closed_) {
                        if (response_.failure_) {
                            std::rethrow_exception(response_.failure_);
                        }
                        if (response_.flags_.pool_closed_) {
                            throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP client tunnel failed");
                        }
                        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP client tunnel output stopped");
                    }
                };
                require_open();
                auto lane = acquire_lane(output.operation_active_, "HTTP client output operation is already active");
                while (!bytes.empty()) {
                    require_open();
                    const auto chunk = bytes.substr(0, tunnel.config_.max_chunk_bytes_.value());
                    const http_client_output_queue::borrowed_chunk pending(output, chunk);
                    while (pending.pending()) {
                        co_await output.space_.wait();
                    }
                    if (output.chunk_ready()) {
                        require_open();
                    }
                    last_active_ms_ = steady_stamp_ms();
                    bytes.remove_prefix(chunk.size());
                }
            }
            if (end == http_stream_end::end_stream) {
                const auto finished = co_await tunnel_.stream().finish();
                if (!finished) {
                    co_return transport_error(finished.error());
                }
            }
            co_return std::error_code{};
        } catch (const client_failure_exception& error) {
            co_return transport_error(error.code());
        }
    }
    [[nodiscard]] std::error_code on_eof_before_close() const noexcept {
        return make_error_code(http_client_errc::websocket_eof_before_close);
    }
    void abort() noexcept {
        response_.tunnel()->stream_.abort();
        response_.body_signal_.notify();
    }
    http_client_response_state& response() noexcept {
        return response_;
    }

private:
    static std::error_code transport_error(std::error_code code) noexcept {
        if (code == std::errc::timed_out) {
            return std::make_error_code(std::errc::timed_out);
        }
        if (code == std::errc::operation_canceled) {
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
        worker_(pool.worker()),
        retire_signal_(worker_),
        connection_(http_client_websocket_transport(std::move(tunnel), last_active_ms_), worker_, websocket_runtime_options{
                                                                                                      .protocol_ = {.receive_message_limit_ = protocol_byte_limit::limited(message_limit), .send_message_limit_ = protocol_byte_limit::limited(message_limit), .compression_ = handshake.compression_, .role_ = websocket_protocol_role::client, .deflater_ = deflate.deflater_},
                                                                                                      .subprotocol_ = std::move(handshake.selected_subprotocol_),
                                                                                                      .lifecycle_ = lifecycle,
                                                                                                  }) {
        // Tunnel writes report progress per chunk, so a slow but moving
        // write is not mistaken for a stalled peer.
        websocket_runtime_access::core(connection_.session()).bind_activity_clock(last_active_ms_);
    }
    static void retire(void* target) noexcept {
        auto& self = *static_cast<client_websocket_session*>(target);
        self.retiring_ = true;
        self.retire_signal_.notify();
    }
    static task<void> run(std::shared_ptr<client_websocket_session> self, stop_token pool_stop) {
        auto stop_registration = pool_stop.register_callback([self = self.get()]() noexcept {
            self->retire_signal_.notify();
        });
        auto& response = self->connection_.transport().response();
        while (!self->retiring_ && !response.flags_.pool_closed_ && !pool_stop.stop_requested()) {
            co_await self->retire_signal_.wait();
        }
        stop_registration.reset();
        try {
            co_await self->connection_.session().join();
        } catch (...) {
            report_unhandled_failure("WebSocket client session", std::current_exception());
        }
    }

private:
    worker_ref worker_;
    worker_signal retire_signal_;
    std::int64_t last_active_ms_{steady_stamp_ms()};
    bool retiring_{false};

public:
    websocket_session_connection<http_client_websocket_transport> connection_;
};

}  // namespace ruvia::detail

namespace ruvia {

http_client_websocket_request::http_client_websocket_request(const http_executor& client, std::string_view path) :
    http_client_request_builder(client),
    path_(path),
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
task<tl::expected<websocket, http_client_failure>> http_client_websocket_request::connect() && {
    require_worker();
    return client_.registration_.attach(connect_owned(std::move(*this)));
}
task<tl::expected<websocket, http_client_failure>> http_client_websocket_request::connect_owned(http_client_websocket_request request) {
    request.client_.registration_.require_active();
    const auto connect_limit = request.request_options_.timeouts_.connect_;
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
        stored.emplace(std::string("GET"), std::move(request.path_));
        stored->informational_ = detail::share_http_client_informational(std::move(request.request_options_.informational_));
        stored->options_ = detail::http_client_stored_request_options(std::move(request.request_options_));
        stored->pool_owner_ = request.client_.pool_owner_;
        stored->set_host_stop(request.client_.host_stop_token_);
        stored->set_tunnel(pool.config().authority_, "websocket");
        stored->set_websocket(handshake);
    }
    std::vector<std::string>(request.subprotocols_.get_allocator()).swap(request.subprotocols_);
    try {
        // The opening deadline covers admission, transport establishment and every
        // handshake byte, but must not become the established tunnel's lifetime.
        // After opening, user cancellation belongs to each operation's snapshot.
        stop_source opening_stop;
        auto user_stop = request.client_.options_.stop_token_.register_callback([&opening_stop]() noexcept {
            opening_stop.request_stop();
        });
        bool opening_expired = false;
        worker_timer_registration opening_timer;
        const auto connect_timeout = detail::constrain_http_client_timeout(pool.config().connect_timeout_, connect_limit);
        if (connect_timeout) {
            if (!opening_timer.schedule(pool.worker(), deadline_after(connect_timeout->value()), [&opening_stop, &opening_expired](worker_timer_status outcome) noexcept {
                opening_expired = outcome == worker_timer_status::expired;
                opening_stop.request_stop();
            })) {
                co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::closing), "WebSocket opening timer stopped", std::nullopt, nullptr, false));
            }
        }
        operation_options opening_options{.timeout_ = request.client_.options_.timeout_, .stop_token_ = opening_stop.token()};
        stored->set_headers(std::move(request.headers_));
        auto opened = co_await pool.open_tunnel(std::move(*stored), {}, std::move(opening_options));
        opening_timer.cancel();
        user_stop.reset();
        constexpr std::string_view expired_message = "WebSocket opening handshake timed out";
        if (!opened) {
            if (opening_expired) {
                // The timer cancels the exchange. Only the exchange knows
                // whether any attempt actually submitted request bytes.
                const auto& failure = opened.error();
                co_return tl::unexpected(http_client_failure(std::make_error_code(std::errc::timed_out), expired_message, failure.status(), failure.connection_info(), failure.request_written()));
            }
            co_return tl::unexpected(std::move(opened.error()));
        }
        auto* tunnel = opened->tunnel();
        if (opening_expired) {
            const auto& info = tunnel ? tunnel->connection_info() : opened->response()->connection_info();
            co_return tl::unexpected(http_client_failure(std::make_error_code(std::errc::timed_out), expired_message, std::nullopt, &info));
        }
        if (!tunnel) {
            co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::handshake_rejected), "WebSocket handshake rejected", opened->response()->status(), &opened->response()->connection_info()));
        }
        auto owner = std::make_shared<detail::client_websocket_session>(pool, std::move(*tunnel), std::move(*handshake), request.deflate_, request.lifecycle_, request.max_message_bytes_);
        auto result = owner->connection_.session().open();
        pool.tasks().spawn(detail::client_websocket_session::run(owner, pool.pool_stop_token()));
        result.state_->owner_ = owner;
        result.state_->retire_ = &detail::client_websocket_session::retire;
        co_return result;
    } catch (detail::client_failure_exception& error) {
        co_return tl::unexpected(std::move(error).take_failure());
    }
}
http_client_websocket_request http_executor::websocket(std::string_view path) const {
    registration_.require_active();
    return http_client_websocket_request(*this, path);
}

}  // namespace ruvia
