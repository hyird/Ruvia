#include "client/pool/http_client_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/context.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http1/http1_client_exchange.h"
#include "client/http3/http3_client_connection.h"
#include "client/http3/http3_client_stream.h"
#include "client/pool/http_client_alt_svc.h"
#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_idle_lru.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tcp/client_tcp_transport.h"
#include "transport/tls/client_tls.h"

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_frame.h"
#endif

namespace ruvia::detail {
namespace {
void throw_if_abandoned(const http_client_response_state& state_value) {
    if (state_value.flags_.abandoned_) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP request abandoned before transport admission");
    }
}

}  // namespace

void client_idle_lru_registry::link(http_client_idle_node& node, http_client_idle_kind kind) noexcept {
    node.kind_ = kind;
    node.order_ = worker_limits_->next_idle_order();
    idle_lists_[static_cast<std::size_t>(kind)].push_back(node);
    worker_limits_->link_idle(node);
    enforce_limits();
}

void client_idle_lru_registry::unlink(http_client_idle_node& node) noexcept {
    if (!idle_lists_[static_cast<std::size_t>(node.kind_)].remove(node)) {
        return;
    }
    node.timer_.cancel();
    worker_limits_->unlink_idle(node);
    node.order_ = 0;
}

void client_idle_lru_registry::evict(http_client_idle_node& node) noexcept {
    unlink(node);
    node.evict_(node.owner_);
}

void client_idle_lru_registry::unlink_all() noexcept {
    for (auto& list : idle_lists_) {
        while (auto* node = list.front()) {
            unlink(*node);
        }
    }
}

void client_idle_lru_registry::enforce_limits() noexcept {
    while (idle_lists_[0].size() > limits_.max_idle_http1_) {
        evict(*idle_lists_[0].front());
    }
    while (idle_lists_[1].size() > limits_.max_idle_multiplexed_) {
        evict(*idle_lists_[1].front());
    }
    worker_limits_->enforce_idle_limits();
}

bool client_idle_lru_registry::close_least_recent(std::optional<http_client_idle_kind> kind) noexcept {
    if (kind.has_value()) {
        auto* const victim = idle_lists_[static_cast<std::size_t>(*kind)].front();
        if (victim == nullptr) {
            return false;
        }
        evict(*victim);
        return true;
    }
    auto* const oldest_http1 = idle_lists_[0].front();
    auto* const oldest_mux = idle_lists_[1].front();
    if (oldest_http1 == nullptr && oldest_mux == nullptr) {
        return false;
    }
    auto* const victim = (oldest_http1 != nullptr && (oldest_mux == nullptr || oldest_http1->order_ < oldest_mux->order_))
        ? oldest_http1
        : oldest_mux;
    evict(*victim);
    return true;
}

http_client_response_cancellation::http_client_response_cancellation(http_client_response_state& response, function_ref<void() noexcept> cancel) noexcept :
    response_(response),
    cancel_(cancel) {
    response_.exchange_control()->cancellation_ = this;
}

http_client_response_cancellation::~http_client_response_cancellation() {
    if (auto* ex = response_.exchange_control(); ex->cancellation_ == this) {
        ex->cancellation_ = nullptr;
    }
}

void http_client_response_cancellation::arm(const stop_token& stop) {
    registration_.arm(response_.memory_domain().worker(), stop, function_ref<void() noexcept>::from_member<&http_client_response_cancellation::cancel>(*this));
}

void http_client_response_cancellation::cancel() noexcept {
    if (const auto callback = std::exchange(cancel_, nullptr)) {
        callback();
    }
}

struct http_client_pool::request_admission final {
    http_client_pool& pool_;
    bool in_flight_{false};

    explicit request_admission(http_client_pool& pool) :
        pool_(pool) {
        enqueue();
    }
    request_admission(const request_admission&) = delete;
    request_admission& operator=(const request_admission&) = delete;
    void enqueue() {
        if (pool_.requests_buffered_ >= pool_.config_.max_buffered_requests_) {
            throw client_failure_exception(make_error_code(http_client_errc::queue_full), "HTTP client request buffer is full");
        }
        if (std::exchange(in_flight_, false)) {
            --pool_.requests_in_flight_;
        }
        ++pool_.requests_buffered_;
    }
    void admit() noexcept {
        if (!std::exchange(in_flight_, true)) {
            --pool_.requests_buffered_;
            ++pool_.requests_in_flight_;
        }
    }
    ~request_admission() {
        if (in_flight_) {
            --pool_.requests_in_flight_;
        } else {
            --pool_.requests_buffered_;
        }
    }
};

http_client_pool::http_client_pool(asio::io_context& io_context, const worker_ref& worker_value, http_client_config_storage config, const http_client_worker_services& services) :
    io_context_(io_context),
    worker_(worker_value),
    config_(std::move(config)),
    origin_(config_.fixed_origin_ ? std::optional(config_.origin()) : std::nullopt),
    advertisement_inbox_(worker_, config_.advertisements_),
    result_budget_domain_(services.result_budget_),
    worker_limits_(services.limits_),
    tls_context_(asio::ssl::context::tls_client),
    background_tasks_(worker_),
    idle_lru_(*worker_limits_, config_.connection_limits_),
    admission_signal_(worker_),
    reclaim_signal_(worker_),
    dns_changed_(worker_) {
    if (!config_.dial_host_.empty()) {
        require_client_host_lookup(config_.dial_host_, worker_);
    }
    if (config_.scheme_ == http_scheme::https && (config_.tls_.trust_store_.has_value() || (!config_.tls_.verifies_peer() && !config_.tls_.has_identity_))) {
        configure_client_tls_context(*tls_context_.native_handle(), config_.tls_);
        tls_ready_ = true;
    }
    response_memory_ = http_client_response_memory_domain::create(worker_, result_budget_domain_);
}

task<void> http_client_pool::prepare_tls(const operation_deadline& timeout, stop_token stop, http_client_response_state& response) {
    // Only an upload exposes a handle before TLS preparation finishes.
    // Abandoning a follower must not wait for the leader's blocking read.
    stop_source abandoned;
    const auto cancel = [&abandoned]() noexcept {
        abandoned.request_stop();
    };
    http_client_response_cancellation waiter(response, cancel);
    const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = std::move(stop)}, dns_stop_.token(), response.upload() ? abandoned.token() : stop_token{});
    const stop_token& cancellation = linked.options().stop_token_;
    std::optional<client_tls_config_storage> prepared;
    std::exception_ptr failure;
    try {
        prepared.emplace(co_await prepare_client_tls_config(worker_, config_.tls_, linked.options()));
    } catch (const std::bad_alloc&) {
        throw;
    } catch (...) {
        failure = std::current_exception();
    }
    require_open();
    if (cancellation.stop_requested()) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP TLS preparation cancelled");
    }
    if (timeout.expired()) {
        throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP TLS preparation deadline expired");
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (!tls_ready_) {
        configure_client_tls_context(*tls_context_.native_handle(), *prepared);
        config_.tls_.trust_store_ = std::move(prepared->trust_store_);
        config_.tls_.certificate_ = std::move(prepared->certificate_);
        tls_ready_ = true;
    }
}

std::uint64_t http_client_pool::next_connection_id() noexcept {
    const auto id = worker_limits_ != nullptr ? worker_limits_->next_connection_id() : ++next_connection_id_;
    if (id == 0) {
        std::terminate();
    }
    return id;
}

bool http_client_pool::close_connection(std::uint64_t id) noexcept {
    if (id == 0) {
        return false;
    }
    return any_connection([id](auto& connection) noexcept {
        if (connection.connection_id() != id) {
            return false;
        }
        // Local retirement must not look like a retryable peer disconnect.
        // A half-closed tunnel may have no socket read left to report it.
        connection.shutdown();
        return true;
    });
}

http_client_pool::~http_client_pool() {
    if ((response_memory_ && response_memory_->active()) || !idle_lru_.empty()) {
        close_now();
    }
}

void http_client_pool::close_now() noexcept {
    if (std::exchange(closing_, true)) {
        return;
    }
    dns_refresh_timer_.cancel();
    dns_stop_.request_stop();
    unlink_all_idle();
    admission_signal_.notify();
    reclaim_signal_.notify();
    for_each_connection([](auto& connection_value) noexcept {
        connection_value.shutdown();
    });
}

task<void> http_client_pool::join() {
    if (background_joined_) {
        co_return;
    }
    background_joined_ = true;
    dns_refresh_timer_.cancel();
    unlink_all_idle();
    std::exception_ptr failure;
    try {
        co_await background_tasks_.join();
    } catch (...) {
        if (background_tasks_.size() != 0) {
            std::terminate();
        }
        failure = std::current_exception();
    }
    while (dns_active_ != 0) {
        co_await dns_changed_.wait();
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (auto& connection_value : http3_connections_.owners()) {
        if (connection_value) {
            co_await connection_value->join();
        }
    }
#endif
    response_memory_->detach_transport_bindings(*this);
#ifdef RUVIA_ENABLE_HTTP2
    push_inbox_.clear();
#endif
    advertisement_inbox_.retire();
    response_memory_.reset();
    unlink_all_idle();
    connections_.clear();
#ifdef RUVIA_ENABLE_HTTP3
    http3_connections_.clear();
#endif
    dns_addresses_ = {};
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

http_client_stats http_client_pool::stats() const noexcept {
    return {
        .buffered_requests_ = requests_buffered_,
        .in_flight_requests_ = requests_in_flight_,
        .completed_requests_ = completed_requests_,
        .failed_requests_ = failed_requests_,
        .plaintext_bytes_sent_ = wire_counters_.sent_,
        .plaintext_bytes_received_ = wire_counters_.received_,
        .idle_connections_with_pending_input_ = idle_connections_with_pending_input_,
        .open_connections_ = open_connections_,
        .idle_connections_ = idle_lru_.idle_count(),
        .dns_refreshes_ = dns_refreshes_,
        .dropped_advertisements_ = advertisement_inbox_.dropped(),
#ifdef RUVIA_ENABLE_HTTP2
        .received_pushes_ = push_inbox_.received(),
        .rejected_pushes_ = push_inbox_.rejected(),
#else
        .received_pushes_ = 0,
        .rejected_pushes_ = 0,
#endif
    };
}

void http_client_pool::spawn_request(http_client_request_storage&& request, operation_options&& options, http_client_response_state& state_value) {
    state_value.head_.request_method_ = classify_http_method(request.method());
    auto charge = http_client_exchange_control_state::reserve(state_value);
    background_tasks_.spawn(execute_into(std::move(request), std::move(options), http_client_response(&state_value), std::move(charge)));
}

task<tl::expected<http_client_tunnel_result, http_client_failure>> http_client_pool::open_tunnel(http_client_request_storage request, http_client_tunnel_config config, operation_options options) {
    try {
        require_accepting();
        http_client_response response(*this);
        auto& state_value = *response.state_;
        auto& tunnel = state_value.emplace_tunnel_mode(config, request.udp_tunnel());
        spawn_request(std::move(request), std::move(options), state_value);
        co_await state_value.await_head("CONNECT handshake failed");
        if (tunnel.accepted_) {
            co_return http_client_tunnel_result(http_client_tunnel(std::move(response)));
        }
        state_value.release_mode();
        co_return http_client_tunnel_result(std::move(response));
    } catch (client_failure_exception& error) {
        co_return tl::unexpected(std::move(error).take_failure());
    }
}

http_client_exchange http_client_pool::open_request(http_client_request_storage request, http_client_upload_config upload, operation_options options, std::unique_ptr<http_client_request> redirect) {
    require_accepting();
    http_client_response response(*this);
    auto& state_value = *response.state_;
    auto& sending = state_value.emplace_upload_mode(upload);
    sending.redirect_request_ = std::move(redirect);
    spawn_request(std::move(request), std::move(options), state_value);
    return http_client_exchange(std::move(response));
}

task<tl::expected<http_client_response, http_client_failure>> http_client_pool::execute(http_client_request_storage request, operation_options options, std::size_t redirect_hops) {
    try {
        require_accepting();
        http_client_response response(*this);
        auto& state_value = *response.state_;
        state_value.redirect_hops_ = redirect_hops;
        spawn_request(std::move(request), std::move(options), state_value);
        co_await state_value.await_head("HTTP client request failed before the response head");
        co_return response;
    } catch (client_failure_exception& error) {
        co_return tl::unexpected(std::move(error).take_failure());
    }
}

task<void> http_client_pool::execute_into(http_client_request_storage request, operation_options options, http_client_response pin, http_client_in_flight_reservation charge) {
    auto* state_value = pin.state_;
    http_client_exchange_control_state ex(*state_value, std::move(charge), &request);
    try {
        throw_if_abandoned(*state_value);
        if (!request.is_tunnel() && http_request_head_view{.method_ = request.method()}.kind() != http_request_head_kind::regular) {
            throw client_failure_exception(make_error_code(http_client_errc::invalid_request), "CONNECT requires the tunnel request entry");
        }
        request.resolve_route(config_);
        const auto timeout = operation_deadline(options.timeout_).constrained_by(config_.request_timeout_);
        if (auto* upload = state_value->upload()) {
            upload->redirect_deadline_ = timeout;
        }
        std::optional<linked_operation_options> linked;
        if (request.informational_) {
            linked.emplace(options, request.host_stop(), request.options_.redirect_stop_, dns_stop_.token());
            ex.informational_stop_ = linked->options().stop_token_;
        } else {
            linked.emplace(options, request.host_stop(), request.options_.redirect_stop_);
        }
        const stop_token& cancellation = linked->options().stop_token_;
        request_admission admission{*this};
        require_open();
        if (config_.scheme_ == http_scheme::https && !tls_ready_) {
            co_await prepare_tls(timeout, cancellation, *state_value);
        }
        client_request_execution execution(request, *state_value, cancellation, timeout, config_, advertisement_inbox_);
        client_attempt_result result;
        do {
            // An attempt can fail before publishing a final head, or switch
            // endpoints on retry. Never carry its reservation into the next.
            struct opening_guard final {
                http_client_pool& pool_;
                http_client_websocket_handshake* websocket_;
                ~opening_guard() {
                    if (websocket_) {
                        pool_.release_websocket_opening(websocket_->opening_);
                    }
                }
            } opening{*this, request.websocket()};
#ifdef RUVIA_ENABLE_HTTP3
            if (execution.use_http3()) {
                result = co_await execute_http3(execution, admission);
            } else
#endif
            {
                result = co_await execute_tcp_request(execution, admission);
            }
        } while (execution.advance(result));
        ++completed_requests_;
    } catch (...) {
        ++failed_requests_;
        std::exception_ptr failure;
        try {
            throw;
        } catch (const client_failure_exception& error) {
            try {
                failure = std::make_exception_ptr(state_value->make_response_error(error.code(), error.failure().message(), error.failure().status()));
            } catch (...) {
                failure = std::current_exception();
            }
        } catch (...) {
            failure = std::current_exception();
        }
        if (auto* upload = state_value->upload(); upload && !state_value->flags_.head_ready_) {
            upload->redirect_request_.reset();
        }
        if (auto* upload = state_value->upload(); state_value->flags_.complete_ && upload && !state_value->failure_ && !state_value->informational_active() && !state_value->flags_.informational_failed_) {
            if (!upload->failure_) {
                upload->failure_ = failure;
            }
        } else {
            state_value->discard_failed_encoded_response();
            state_value->failure_ = failure;
        }
    }
}

void http_client_pool::require_accepting() const {
    if (background_joined_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP client pool is retired", std::nullopt, nullptr, false);
    }
}

void http_client_pool::require_fixed_dial() const {
    // Snapshot lookup matches both host and port. A port taken from each
    // request's authority cannot identify a single snapshot for the alias.
    if (config_.dial_host_.empty() || config_.dial_port_ == 0) {
        throw std::logic_error("HTTP client DNS snapshot requires a fixed dial host and port");
    }
}

void http_client_pool::require_open() const {
    if (closing_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP client pool is closed");
    }
}

template <typename predicate_type>
bool http_client_pool::any_connection(predicate_type&& predicate) noexcept {
    if (connections_.any_of(predicate)) {
        return true;
    }
#ifdef RUVIA_ENABLE_HTTP3
    if (http3_connections_.any_of(predicate)) {
        return true;
    }
#endif
    return false;
}

template <typename connection_type>
void http_client_pool::release_connection(connection_type& connection_value) noexcept {
    if (connection_value.users_ == 0) {
        std::terminate();
    }
    if (--connection_value.users_ == 0 && connection_value.fresh_) {
        connection_value.close();
    } else {
        connection_value.on_idle_if_unused();
    }
    if (connection_value.reclaimable()) {
        connection_retired();
    } else {
        admission_changed();
    }
}

http_client_connection* http_client_pool::find_connection(const http_client_response_state& state_value) noexcept {
    const auto* ex = state_value.exchange_control();
    return ex != nullptr ? connections_.find_slot(ex->connection_index_, ex->connection_serial_) : nullptr;
}

void http_client_pool::admission_changed() noexcept {
    admission_signal_.notify();
}

void http_client_pool::connection_retired() noexcept {
    admission_signal_.notify();
    if (reclaimer_started_) {
        reclaim_signal_.notify();
    }
}

void http_client_pool::start_reclaimer() {
    if (!reclaimer_started_) {
        if (!dns_refresh_timer_.registered()) {
            schedule_dns_refresh();
        }
        background_tasks_.spawn(run_reclaimer());
        reclaimer_started_ = true;
    }
}

task<void> http_client_pool::run_reclaimer() {
    while (!closing_) {
        co_await reclaim_signal_.wait();
        if (!closing_) {
            reclaim_connections();
        }
    }
}

void http_client_pool::reclaim_connections() noexcept {
    const auto unlink = [this](http_client_idle_node& node) noexcept {
        unlink_idle(node);
    };
    bool reclaimed = connections_.reclaim(open_connections_, unlink);
#ifdef RUVIA_ENABLE_HTTP3
    reclaimed = http3_connections_.reclaim(open_connections_, unlink) || reclaimed;
#endif
    if (reclaimed) {
        admission_signal_.notify();
    }
}

void http_client_pool::link_idle(http_client_idle_node& node, http_client_idle_kind kind) noexcept {
    if (closing_ || node.pool_link_.linked()) {
        return;
    }
    // The idle deadline and the two LRU links have exactly the same lifetime.
    // Claiming the node disarms expiry before any transport operation can wait.
    if (const auto& timeout = config_.idle_timeout_) {
        try {
            if (!node.timer_.schedule(worker_, deadline_after(timeout->value()), [&node](worker_timer_status status) noexcept {
                if (status == worker_timer_status::expired) {
                    node.pool_->evict_idle_node(node);
                }
            })) {
                node.evict_(node.owner_);
                return;
            }
        } catch (...) {
            node.evict_(node.owner_);
            return;
        }
    }
    idle_lru_.link(node, kind);
}

void http_client_pool::unlink_idle(http_client_idle_node& node) noexcept {
    idle_lru_.unlink(node);
}

void http_client_pool::evict_idle_node(http_client_idle_node& node) noexcept {
    idle_lru_.evict(node);
}

void http_client_pool::unlink_all_idle() noexcept {
    idle_lru_.unlink_all();
}

bool http_client_pool::close_least_recent_idle(std::optional<http_client_idle_kind> kind) noexcept {
    return idle_lru_.close_least_recent(kind);
}

bool http_client_pool::admits_new_connection() noexcept {
    const auto& max_open = config_.connection_limits_.max_open_;
    if (!max_open || open_connections_ < max_open->value()) {
        return true;
    }
    const bool reclaiming = any_connection([](const auto& owner) noexcept {
        return owner.users_ == 0 && !owner.idle();
    });
    if (reclaiming) {
        return false;
    }
    (void)close_least_recent_idle(std::nullopt);
    return false;
}

// Selection, claim and publication run on the same worker without suspension.
// Only a negotiated multiplexed session can admit concurrent TCP users.
template <typename connection_type, typename select_fn>
task<connection_type*> http_client_pool::acquire_connection(client_request_execution& execution, request_admission& admission, select_fn select) {
    auto& response = execution.response_;
    http_client_response_cancellation waiter(response, function_ref<void() noexcept>::from_member<&http_client_pool::admission_changed>(*this));
    waiter.arm(execution.stop_);
    const auto& bound = execution.deadlines_.active_deadline();
    worker_timer_registration timer;
    for (;;) {
        require_open();
        throw_if_abandoned(response);
        if (execution.stop_.stop_requested()) {
            throw_http_client_wait_failure(wait_status::cancelled, "HTTP client connection pool acquire");
        }
        if (bound.expired()) {
            throw_http_client_wait_failure(wait_status::timed_out, "HTTP client connection pool acquire");
        }
        if (auto* selected = select()) {
            unlink_idle(selected->idle_node_);
            admission.admit();
            auto& exchange = *response.exchange_control();
            exchange.connection_index_ = selected->index();
            exchange.connection_serial_ = selected->serial();
            co_return selected;
        }
        if (admission.in_flight_) {
            admission.enqueue();
        }
        if (const auto deadline = bound.deadline(); deadline && !timer.registered()) {
            // A cancelled timer wakes the same loop. If still queued, the
            // stopped timer queue rejects rearming instead of losing the bound.
            const bool scheduled = timer.schedule(worker_, *deadline, [this](worker_timer_status) noexcept {
                admission_changed();
            });
            if (!scheduled) {
                throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP client connection pool acquire");
            }
        }
        co_await admission_signal_.wait();
    }
}

http_client_connection* http_client_pool::select_tcp_connection(const http_client_request_storage& request, client_alpn offer, std::optional<std::uint64_t> reuse_hash) {
    const auto& route = request.route();
#ifdef RUVIA_ENABLE_HTTP2
    const bool may_multiplex = offer == client_alpn::http2 || offer == client_alpn::negotiate;
#endif
    const auto serves_route = [&route, offer](const http_client_connection& candidate) noexcept {
        return candidate.serves(route.dial_host_, route.dial_port_, route.server_name_, offer);
    };
    http_client_connection* chosen = nullptr;
    http_client_connection* reconnectable = nullptr;
    bool negotiating = false;
    if (reuse_hash) {
        connections_.for_each_route(*reuse_hash, [&](http_client_connection& candidate) noexcept {
            if (candidate.users_ == 0 && candidate.idle_unconnected()) {
                if (reconnectable == nullptr && serves_route(candidate)) {
                    reconnectable = &candidate;
                }
                return true;
            }
#ifdef RUVIA_ENABLE_HTTP2
            if (candidate.protocol_ == http_client_connection::protocol_type::http2) {
                if (candidate.available_http2_request_streams() != 0 && serves_route(candidate)) {
                    chosen = &candidate;
                    return false;
                }
                return true;
            }
#endif
            if (candidate.users_ != 0) {
#ifdef RUVIA_ENABLE_HTTP2
                negotiating = negotiating || (may_multiplex && candidate.protocol_ == http_client_connection::protocol_type::unknown && serves_route(candidate));
#endif
                return true;
            }
            // Reuse the most recently idle HTTP/1 connection so older ones age out.
            if (candidate.protocol_ == http_client_connection::protocol_type::http1 && candidate.connected_ && (chosen == nullptr || candidate.idle_order() > chosen->idle_order()) && serves_route(candidate)) {
                chosen = &candidate;
            }
            return true;
        });
    }
    if (chosen == nullptr && !negotiating) {
        chosen = reconnectable;
    }
    if (chosen == nullptr && !negotiating && admits_new_connection()) {
        start_reclaimer();
        chosen = connections_.emplace(reuse_hash, ++next_connection_serial_, open_connections_, [&](std::size_t index, std::uint64_t serial) {
            return std::make_unique<http_client_connection>(*this, index, serial, route.dial_host_, route.dial_port_, route.server_name_, route.alias_transport_, offer);
        });
    }
    return chosen;
}

task<client_attempt_result> http_client_pool::execute_tcp_request(client_request_execution& execution, request_admission& admission) {
    const auto& request = execution.request_;
    const auto& route = request.route();
    const auto reuse_hash = request.options_.fresh_connection_ ? std::nullopt : std::optional(transport_route_hash(route.dial_host_, route.dial_port_, route.server_name_));
    auto& connection = *(co_await acquire_connection<http_client_connection>(execution, admission, [this, &request, offer = execution.tcp_offer(), reuse_hash] {
        return select_tcp_connection(request, offer, reuse_hash);
    }));
    const connection_use_guard use(*this, connection);
    if (auto* websocket = request.websocket(); websocket && connection.connected_) {
        const dns_resolve_result peer{.literal_ = connection.transport_.peer_endpoint()};
        co_await acquire_websocket_opening(websocket->opening_, peer, execution);
        if (!connection.connected_) {
            co_return client_attempt_status::unprocessed;
        }
    }
    const bool reused = co_await connection.ensure_connected(execution);
#ifdef RUVIA_ENABLE_HTTP2
    if (connection.protocol_ == http_client_connection::protocol_type::http2) {
        co_return co_await connection.execute_http2(execution);
    }
#endif
    connection.capture_connection_info(execution.response_, reused);
    try {
        http1_client_exchange exchange(*this, connection);
        co_await exchange.run(request, execution.deadlines_, execution.stop_, execution.response_);
    } catch (...) {
        connection.close();
        connection.retain_idle_buffers();
        co_return client_connection_loss{std::current_exception()};
    }
    co_return client_attempt_status::complete;
}

void http_client_pool::abandon_response(http_client_response_state& state_value, bool malformed) noexcept {
    if (state_value.flags_.abandoned_) {
        return;
    }
    state_value.flags_.abandoned_ = true;
    if (state_value.accepted_tunnel()) {
        state_value.body_signal_.notify();
    }
    state_value.request_informational_stop();
    const bool bound = state_value.visit_stream([malformed](auto& stream) noexcept {
        stream.abandon(malformed);
    });
    if (!bound) {
        if (const auto* ex = state_value.exchange_control(); ex && ex->cancellation_) {
            ex->cancellation_->cancel();
        } else if (auto* const conn = find_connection(state_value); conn && conn->http1_response_ == &state_value) {
            conn->close();
        }
    }
    if (auto* output = state_value.output()) {
        output->stop();
    }
    state_value.notify_producer_space();
}

#ifdef RUVIA_ENABLE_HTTP3
bool http_client_pool::can_observe_alt_svc(const http_client_route& route) const noexcept {
    return advertisement_inbox_.can_observe_alt_svc(config_, route);
}
#endif

void http_client_pool::observe_alt_svc(const http_client_route& route, const http_header_range_view& fields, std::optional<std::time_t> request_time) {
    advertisement_inbox_.observe_alt_svc(config_, route, fields, request_time);
}

#ifdef RUVIA_ENABLE_HTTP3
http3_client_connection* http_client_pool::find_http3_connection(const http_client_response_state& state_value) noexcept {
    const auto* ex = state_value.exchange_control();
    return ex != nullptr ? http3_connections_.find_slot(ex->connection_index_, ex->connection_serial_) : nullptr;
}

http3_client_connection* http_client_pool::select_http3_connection(std::string_view host, std::uint16_t port, std::string_view server_name, std::optional<std::uint64_t> reuse_hash) {
    http3_client_connection* selected = nullptr;
    bool negotiating = false;
    if (reuse_hash) {
        http3_connections_.for_each_route(*reuse_hash, [&](http3_client_connection& owner) noexcept {
            if (!owner.serves(host, port, server_name)) {
                return true;
            }
            if (owner.available() != 0) {
                selected = &owner;
                return false;
            }
            // Keep followers in the bounded, cancellable admission queue
            // until selection publishes a session or retires the attempt.
            negotiating = negotiating || (owner.connecting() && owner.users_ < config_.http3_.max_concurrent_streams_.value());
            return true;
        });
    }
    if (selected == nullptr && !negotiating && admits_new_connection()) {
        if (!http3_tls_) {
            http3_tls_ = std::make_unique<http3_client_tls>(*this);
        }
        start_reclaimer();
        selected = http3_connections_.emplace(reuse_hash, ++next_connection_serial_, open_connections_, [&](std::size_t index, std::uint64_t serial) {
            return std::make_unique<http3_client_connection>(*this, *http3_tls_, index, serial, host, port, server_name);
        });
    }
    return selected;
}

task<client_attempt_result> http_client_pool::execute_http3(client_request_execution& execution, request_admission& admission) {
    const auto& request = execution.request_;
    const auto& route = request.route();
    std::string alt_used_with_port;
    std::string_view alt_used;
    auto host = route.dial_host_;
    auto port = route.dial_port_;
    if (const auto* alternative = execution.alternative()) {
        host = http_client_alt_svc_dial_host(alternative->advertised_host_, route.dial_host_);
        port = alternative->port_;
        if (std::ranges::none_of(request.headers(), [](const http_header& field) {
            return http_ascii_equals_ignore_case(field.name(), "alt-used");
        })) {
            const auto advertised_host = alternative->host(route.origin_.host());
            if (port == 443) {
                alt_used = advertised_host;
            } else {
                alt_used_with_port.reserve(advertised_host.size() + 6);
                alt_used_with_port.append(advertised_host).push_back(':');
                append_decimal(alt_used_with_port, port);
                alt_used = alt_used_with_port;
            }
        }
    }
    const auto reuse_hash = request.options_.fresh_connection_ ? std::nullopt : std::optional(transport_route_hash(host, port, route.server_name_));
    auto& connection = *(co_await acquire_connection<http3_client_connection>(execution, admission, [this, host, port, &route, reuse_hash] {
        return select_http3_connection(host, port, route.server_name_, reuse_hash);
    }));
    const connection_use_guard use(*this, connection);
    auto result = co_await connection.execute(execution, alt_used);
    if (const auto* status = std::get_if<client_attempt_status>(&result); status && *status == client_attempt_status::alternative_failed) {
        advertisement_inbox_.alt_svc().mark_broken(route, host, port);
    }
    co_return result;
}

task<tl::expected<std::optional<http_tunnel_input>, std::error_code>> http_client_pool::read_http3_tunnel_input(http_client_response pin, operation_options operation) {
    auto& state = *pin.state_;
    auto lane = acquire_lane(state.flags_.body_operation_active_, "HTTP/3 tunnel input is already active");
    try {
        const http_client_operation_interruption interruption(state, http_client_operation_lane::read, operation);
        for (;;) {
            state.throw_if_tunnel_aborted();
            state.release_consumed_body_prefix();
            if (state.body_.offset_ < state.body_.buffered_.size()) {
                http_tunnel_input result{state.body_.buffered_.take_string_from(state.body_.offset_), false};
                state.body_.offset_ = 0;
                state.shrink_body_in_flight();
                state.notify_producer_space();
                if (auto* const tunnel = state.tunnel()) {
                    tunnel->bytes_received_ += result.bytes_.size();
                }
                co_return std::optional<http_tunnel_input>{std::move(result)};
            }
            if (state.body_.pending_offset_ < state.body_.pending_.size()) {
                http_tunnel_input result{state.body_.pending_.take_string_from(state.body_.pending_offset_), false};
                state.body_.pending_offset_ = 0;
                state.shrink_body_in_flight();
                state.release_response_credit();
                if (auto* const tunnel = state.tunnel()) {
                    tunnel->bytes_received_ += result.bytes_.size();
                }
                co_return std::optional<http_tunnel_input>{std::move(result)};
            }
            if (auto* const tunnel = state.tunnel()) {
                if (auto payload = tunnel->take_http3_datagram()) {
                    tunnel->bytes_received_ += payload->size();
                    co_return std::optional<http_tunnel_input>{http_tunnel_input{std::move(*payload), true}};
                }
            }
            state.rethrow_response_failure();
            if (state.flags_.pool_closed_) {
                co_return tl::unexpected(make_error_code(http_client_errc::closing));
            }
            if (state.receive_complete()) {
                co_return std::optional<http_tunnel_input>{std::nullopt};
            }
            if (state.pool_ == nullptr) {
                co_return tl::unexpected(make_error_code(http_client_errc::closing));
            }
            co_await state.body_signal_.wait();
            state.throw_if_read_interrupted();
        }
    } catch (const client_failure_exception& error) {
        co_return tl::unexpected(error.code());
    }
}

task<tl::expected<bool, std::error_code>> http_client_pool::send_http3_datagram(http_client_response pin, std::string_view payload, operation_options operation) {
    auto& state = *pin.state_;
    auto* const tunnel = state.accepted_tunnel();
    if (tunnel == nullptr) {
        co_return tl::unexpected(make_error_code(http_client_errc::closing));
    }
    auto lane = acquire_lane(tunnel->output_.operation_active_, "HTTP/3 tunnel output is already active");
    try {
        const http_client_operation_interruption interruption(state, http_client_operation_lane::output, operation);
        http_client_tunnel_state::require_write(state);
        auto* const connection_value = state.pool_ && state.bound_stream<http3_client_stream>() ? state.pool_->find_http3_connection(state) : nullptr;
        if (connection_value == nullptr) {
            co_return tl::unexpected(make_error_code(http_client_errc::closing));
        }
        try {
            const bool sent = co_await connection_value->send_datagram(state, std::as_bytes(std::span(payload.data(), payload.size())));
            state.throw_if_output_interrupted();
            if (sent) {
                tunnel->bytes_sent_ += payload.size();
            }
            co_return sent;
        } catch (const client_failure_exception&) {
            state.throw_if_output_interrupted();
            throw;
        }
    } catch (const client_failure_exception& error) {
        co_return tl::unexpected(error.code());
    }
}

task<tl::expected<void, http_client_failure>> http_client_pool::migrate_http3(std::shared_ptr<http_client_pool> self, ip_address local_address, std::uint16_t port, operation_options options, stop_token host_stop) {
    try {
        self->require_accepting();
        if (self->closing_) {
            co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::closing), "HTTP client pool is closed", std::nullopt, nullptr, false));
        }
        const auto timeout = operation_deadline(self->config_.connect_timeout_).constrained_by(options.timeout_);
        const linked_operation_options linked(options, host_stop);
        const stop_token& cancellation = linked.options().stop_token_;
        if (cancellation.stop_requested()) {
            co_return tl::unexpected(http_client_failure(std::make_error_code(std::errc::operation_canceled), "HTTP/3 migration cancelled", std::nullopt, nullptr, false));
        }
        std::vector<std::pair<std::size_t, std::uint64_t>> active;
        const auto& owners = self->http3_connections_.owners();
        for (std::size_t index = 0; index != owners.size(); ++index) {
            if (owners[index] && owners[index]->active()) {
                active.emplace_back(index, owners[index]->serial());
            }
        }
        bool migrated = false;
        for (const auto& [index, serial] : active) {
            if (index < owners.size() && owners[index] && owners[index]->serial() == serial && owners[index]->active()) {
                co_await owners[index]->migrate(local_address, port, timeout, cancellation);
                migrated = true;
            }
        }
        if (!migrated) {
            co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::protocol_unavailable), "no active HTTP/3 connection to migrate", std::nullopt, nullptr, false));
        }
        co_return tl::expected<void, http_client_failure>{};
    } catch (client_failure_exception& error) {
        co_return tl::unexpected(std::move(error).take_failure());
    }
}
#endif

http_client_worker_limits::http_client_worker_limits(const http_client_worker_config& config) :
    max_idle_http1_(config.max_idle_http1_),
    max_idle_multiplexed_(config.max_idle_multiplexed_),
    max_dns_refreshes_(config.max_concurrent_dns_refreshes_.value()) {
}

void http_client_worker_limits::enforce_idle_limits() noexcept {
    enforce_idle_limit(http_client_idle_kind::http1, max_idle_http1_);
    enforce_idle_limit(http_client_idle_kind::multiplexed, max_idle_multiplexed_);
}

void http_client_worker_limits::enforce_idle_limit(http_client_idle_kind kind, std::size_t maximum) noexcept {
    auto& list = idle_lists_[static_cast<std::size_t>(kind)];
    while (list.size() > maximum) {
        auto* const oldest = list.front();
        if (oldest == nullptr) {
            return;
        }
        oldest->pool_->evict_idle_node(*oldest);
    }
}

bool http_client_worker_limits::try_begin_dns_refresh() noexcept {
    if (dns_refreshes_ == max_dns_refreshes_) {
        return false;
    }
    ++dns_refreshes_;
    return true;
}

void http_client_worker_limits::end_dns_refresh() noexcept {
    --dns_refreshes_;
}

http_client_worker_services make_http_client_worker_services(const http_client_worker_config& config) {
    return {
        .result_budget_ = std::make_shared<http_client_result_budget_domain>(config.result_budget_),
        .limits_ = std::make_shared<http_client_worker_limits>(config),
    };
}

std::error_code http_client_abort_error(client_abort_reason reason) noexcept {
    switch (reason) {
        case client_abort_reason::timeout:
            return std::make_error_code(std::errc::timed_out);
        case client_abort_reason::cancelled:
            return std::make_error_code(std::errc::operation_canceled);
        case client_abort_reason::none:
        case client_abort_reason::closing:
            break;
    }
    return make_error_code(http_client_errc::closing);
}

std::error_code http_client_transport_error(const client_transport_result& result) noexcept {
    switch (result.status_) {
        case client_transport_status::aborted:
            return http_client_abort_error(result.abort_);
        case client_transport_status::resolve_failed:
            return result.error_ == asio::error::no_buffer_space ? make_error_code(http_client_errc::queue_full) : make_error_code(http_client_errc::resolve_failed);
        case client_transport_status::connect_failed:
            return make_error_code(http_client_errc::connect_failed);
        case client_transport_status::tls_failed:
            return make_error_code(http_client_errc::tls_failed);
        case client_transport_status::ok:
        case client_transport_status::eof:
        case client_transport_status::io_failed:
            break;
    }
    return result.error_ == std::errc::protocol_error ? make_error_code(http_client_errc::protocol_error) : make_error_code(http_client_errc::io_error);
}

std::string_view http_client_error_message(std::error_code code) noexcept {
    if (code == std::make_error_code(std::errc::timed_out)) {
        return "HTTP client request timed out";
    }
    if (code == std::make_error_code(std::errc::operation_canceled)) {
        return "HTTP client request cancelled";
    }
    if (code == make_error_code(http_client_errc::closing)) {
        return "HTTP client pool is closing";
    }
    if (code == make_error_code(http_client_errc::response_too_large)) {
        return "HTTP response exceeds configured byte limit";
    }
    if (code == make_error_code(http_client_errc::tls_failed)) {
        return "HTTP client TLS connection failed";
    }
    if (code == make_error_code(http_client_errc::io_error)) {
        return "HTTP client connection failed";
    }
    if (code == make_error_code(http_client_errc::protocol_error)) {
        return "HTTP protocol failed";
    }
    if (code == make_error_code(http_client_errc::handshake_rejected)) {
        return "WebSocket handshake was rejected";
    }
    if (code == make_error_code(http_client_errc::message_too_large)) {
        return "WebSocket message exceeds configured byte limit";
    }
    return "HTTP request failed";
}

void throw_http_client_abort(client_abort_reason reason) {
    const auto code = http_client_abort_error(reason);
    throw client_failure_exception(code, http_client_error_message(code));
}

void throw_http_client_wait_failure(wait_status status, std::string_view operation) {
    switch (status) {
        case wait_status::timed_out:
            throw client_failure_exception(std::make_error_code(std::errc::timed_out), std::string(operation).append(" timed out"));
        case wait_status::cancelled:
            throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), std::string(operation).append(" cancelled"));
        case wait_status::closed:
        case wait_status::worker_stopping:
            throw client_failure_exception(make_error_code(http_client_errc::closing), http_client_error_message(make_error_code(http_client_errc::closing)));
        case wait_status::value:
            break;
    }
    std::terminate();
}

}  // namespace ruvia::detail
