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
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/context.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http1/http1_client_exchange.h"
#include "client/http3/http3_client_connection.h"
#include "client/pool/http_client_alt_svc.h"
#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_idle_lru.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/dns_resolver.h"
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
#include "ruvia/pool_lease.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_frame.h"
#endif

namespace ruvia::detail {
namespace {
void throw_if_abandoned(const http_client_response_state& state_value) {
    if (state_value.flags_.abandoned_) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP request abandoned before transport admission");
    }
}

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)
// Neither driver has submitted HEADERS. Reselect for this WebSocket only;
// the connection and its route remain usable for other requests.
void prepare_websocket_fallback(const http_client_request_storage& request, bool has_alternative, http_client_exchange_control_state& exchange, client_exchange_deadline_tracker& deadlines) {
    if (!request.websocket() || !has_alternative) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "peer did not enable Extended CONNECT");
    }
    exchange.prepare_retry();
    deadlines.begin_acquire();
}
#endif
}  // namespace

void client_idle_lru_registry::link(http_client_idle_node& node, http_client_idle_kind kind, bool closing) noexcept {
    if (closing) {
        return;
    }
    if (node.linked_) {
        unlink(node);
    }
    node.kind_ = kind;
    node.order_ = worker_limits_->next_idle_order();
    node.linked_ = true;
    idle_lists_[static_cast<std::size_t>(kind)].push_back(node);
    worker_limits_->link_idle(node);
    enforce_limits();
}

void client_idle_lru_registry::unlink(http_client_idle_node& node) noexcept {
    if (!node.linked_) {
        node.order_ = 0;
        return;
    }
    idle_lists_[static_cast<std::size_t>(node.kind_)].erase(node);
    worker_limits_->unlink_idle(node);
    node.linked_ = false;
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

http_client_cancellation_guard::directory_lease::directory_lease(http_client_pool& pool, http_client_cancel_entry& entry) :
    pool_(pool),
    ticket_(pool.register_cancellation(entry)) {}

http_client_cancellation_guard::directory_lease::~directory_lease() {
    pool_.unregister_cancellation(ticket_);
}

http_client_cancellation_guard::http_client_cancellation_guard(http_client_pool& pool, void* context, void (*on_cancel)(void*) noexcept) :
    entry_{.context_ = context, .cancel_ = on_cancel},
    directory_lease_(pool, entry_),
    registration_(pool.cancellation_target(), registered_ticket_, directory_lease_.ticket_) {}

http_client_cancellation_guard::~http_client_cancellation_guard() {
    registration_.reset();
}

void http_client_cancellation_guard::arm(const stop_token& stop) {
    registration_.arm(stop);
}

http_client_response_cancellation::http_client_response_cancellation(http_client_pool& pool, http_client_response_state& response, void* context, void (*on_cancel)(void*) noexcept) :
    response_(response),
    guard_(pool, context, on_cancel) {
    response_.exchange_control()->cancellation_ticket_ = guard_.ticket();
}

http_client_response_cancellation::~http_client_response_cancellation() {
    if (auto* ex = response_.exchange_control(); ex->cancellation_ticket_ == guard_.ticket()) {
        ex->cancellation_ticket_ = 0;
    }
}

bool can_retry_reused_connection_request(std::optional<std::error_code> failure, const http_client_request_storage& request, const http_client_response_state& response) noexcept {
    return request.options_.allow_replay_ && failure == make_error_code(http_client_errc::io_error) && !response.has_output() && is_http_method_idempotent(request.method()) && !response.flags_.head_ready_ && response.head_.informational_.empty() && !response.flags_.abandoned_;
}

struct http_client_pool::request_admission final {
    http_client_pool& pool_;
    bool in_flight_{false};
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
    cancellation_target_(make_worker_cancellation_target(*this, worker_)),
    background_tasks_(worker_),
    idle_lru_(*worker_limits_, config_.connection_limits_),
    admission_signal_(worker_),
    reclaim_signal_(worker_),
    dns_changed_(worker_) {
    if (!config_.dial_host_.empty()) {
        require_client_host_lookup(config_.dial_host_, worker_);
    }
    if (config_.scheme_ == http_scheme::https && (config_.tls_.trust_store_.has_value() || (config_.tls_.mode_ == client_tls_mode::insecure_skip_verify && !config_.tls_.has_identity_))) {
        configure_client_tls_context(*tls_context_.native_handle(), config_.tls_);
        tls_ready_ = true;
    }
    response_memory_ = http_client_response_memory_domain::create(worker_, result_budget_domain_);
}

task<void> http_client_pool::prepare_tls(const operation_deadline& timeout, stop_token stop) {
    if (config_.scheme_ != http_scheme::https || tls_ready_) {
        co_return;
    }
    const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = std::move(stop)}, dns_stop_.token());
    const stop_token& cancellation = linked.options().stop_token_;
    std::optional<client_tls_config_storage> prepared;
    std::exception_ptr failure;
    try {
        prepared.emplace(co_await prepare_client_tls_config(worker_, config_.tls_, linked.options()));
    } catch (...) {
        failure = std::current_exception();
    }
    require_open();
    if (cancellation.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP TLS preparation cancelled");
    }
    if (timeout.expired()) {
        throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP TLS preparation deadline expired");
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
        if constexpr (std::is_same_v<std::decay_t<decltype(connection)>, http_client_connection>) {
            if (connection.connection_id() == id && connection.connected_) {
                connection.close();
                return true;
            }
        } else {
            if (connection.connection_id() == id) {
                connection.close();
                return true;
            }
        }
        return false;
    });
}

http_client_pool::~http_client_pool() {
    if ((response_memory_ && response_memory_->active()) || !idle_lru_.empty()) {
        close_now();
    }
    cancellation_target_->detach(*this);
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

std::uint64_t http_client_pool::register_cancellation(http_client_cancel_entry& entry) {
    return cancellation_directory_.insert(&entry);
}

void http_client_pool::unregister_cancellation(std::uint64_t ticket) noexcept {
    (void)cancellation_directory_.erase(ticket);
}

void http_client_pool::cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
    if (auto* const entry = cancellation_directory_.erase(cancellation_id)) {
        entry->cancel();
    }
}

void http_client_pool::reprioritize(http_client_response_state& state_value, http_priority priority) {
    if (!worker_.is_current()) {
        std::terminate();
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (state_value.transport() == http_client_response_transport::http2) {
        if (auto* connection_value = find_connection(state_value)) {
            connection_value->reprioritize(state_value, priority);
            return;
        }
    }
#endif
#ifdef RUVIA_ENABLE_HTTP3
    if (state_value.transport() == http_client_response_transport::http3) {
        if (auto* connection_value = find_http3_connection(state_value)) {
            connection_value->reprioritize(state_value, priority);
            return;
        }
    }
#endif
    (void)state_value;
    (void)priority;
    throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "priority updates require HTTP/2 or HTTP/3");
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
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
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

task<tl::expected<http_client_response, http_client_failure>> http_client_pool::execute(http_client_request_storage request, operation_options options) {
    try {
        require_accepting();
        http_client_response response(*this);
        auto& state_value = *response.state_;
        spawn_request(std::move(request), std::move(options), state_value);
        co_await state_value.await_head("HTTP client request failed before the response head");
        co_return response;
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

task<void> http_client_pool::execute_into(http_client_request_storage request, operation_options options, http_client_response pin, http_client_in_flight_reservation charge) {
    auto* state_value = pin.state_;
    http_client_exchange_control_state ex(*state_value, std::move(charge), &request);
    try {
        try {
            throw_if_abandoned(*state_value);
            if (!request.is_tunnel() && http_request_head_view{.method_ = request.method()}.kind() != http_request_head_kind::regular) {
                throw http_client_error(make_error_code(http_client_errc::invalid_request), "CONNECT requires the tunnel request entry");
            }
            request.resolve_route(config_);
        } catch (...) {
            ++failed_requests_;
            throw;
        }
        const auto timeout = operation_deadline(options.timeout_).constrained_by(config_.request_timeout_);
        if (auto* upload = state_value->upload()) {
            upload->redirect_deadline_ = timeout;
        }
        std::optional<linked_operation_options> linked;
        if (request.informational_) {
            linked.emplace(options, request.host_stop(), dns_stop_.token());
            ex.informational_stop_ = linked->options().stop_token_;
        } else {
            linked.emplace(options, request.host_stop());
        }
        const stop_token& cancellation = linked->options().stop_token_;
        if (requests_buffered_ >= config_.max_buffered_requests_) {
            ++failed_requests_;
            throw http_client_error(make_error_code(http_client_errc::queue_full), "HTTP client request buffer is full");
        }
        ++requests_buffered_;
        request_admission admission{*this};
        try {
            require_open();
            if (config_.scheme_ == http_scheme::https && !tls_ready_) {
                co_await prepare_tls(timeout, cancellation);
            }
            const auto* tunnel = state_value->tunnel();
            client_exchange_deadline_tracker deadlines(timeout, {
                                                                    .connect_ = constrain_http_client_timeout(config_.connect_timeout_, request.options_.timeouts_.connect_),
                                                                    .read_ = constrain_http_client_timeout(config_.read_timeout_, request.options_.timeouts_.read_),
                                                                    .write_ = constrain_http_client_timeout(config_.write_timeout_, request.options_.timeouts_.write_),
                                                                    .acquire_ = constrain_http_client_timeout(config_.acquire_timeout_, request.options_.timeouts_.acquire_),
                                                                    .tunnel_idle_ = tunnel != nullptr ? tunnel->config_.idle_timeout_ : std::nullopt,
                                                                    .websocket_ = request.websocket() != nullptr,
                                                                });
            const auto& versions = request.route().versions_;
            if (request.is_upgrade() && !versions.http1_) {
                throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP Upgrade requires HTTP/1.1");
            }
#ifdef RUVIA_ENABLE_HTTP3
            const bool try_http3 = versions.http3_ && ((!versions.http1_ && !versions.http2_) || (!request.is_upgrade() && advertisement_inbox_.has_alt_svc()));
            bool handled_http3 = false;
            if (try_http3) {
                handled_http3 = co_await execute_http3(request, deadlines, cancellation, *state_value, admission);
            }
            if (!handled_http3) {
#endif
                co_await execute_tcp_request(request, deadlines, cancellation, *state_value, admission);
#ifdef RUVIA_ENABLE_HTTP3
            }
#endif
            ++completed_requests_;
        } catch (...) {
            ++failed_requests_;
            throw;
        }
    } catch (...) {
        auto failure = std::current_exception();
        try {
            throw;
        } catch (const http_client_error& error) {
            try {
                failure = std::make_exception_ptr(state_value->make_response_error(error.code(), error.what(), error.status()));
            } catch (...) {
                failure = std::current_exception();
            }
        } catch (...) {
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
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client pool is retired", std::nullopt, nullptr, false);
    }
}

void http_client_pool::require_fixed_dial() const {
    if (config_.dial_host_.empty()) {
        throw std::logic_error("HTTP client alias without a fixed origin or dial host has no DNS snapshot");
    }
}

void http_client_pool::require_open() const {
    if (closing_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client pool is closed");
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
void http_client_pool::claim_connection(connection_type& connection_value, request_admission& admission) noexcept {
    unlink_idle(connection_value.idle_node_);
    ++connection_value.users_;
    admission.admit();
}

template <typename connection_type>
void http_client_pool::release_connection(connection_type& connection_value) noexcept {
    if (connection_value.users_ == 0) {
        std::terminate();
    }
    --connection_value.users_;
    connection_value.on_idle_if_unused();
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
    idle_lru_.link(node, kind, closing_);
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
    if (!max_open || open_connections_ < *max_open) {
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

void http_client_pool::throw_if_admission_ended(const stop_token& stop, const http_client_response_state& state_value) const {
    require_open();
    throw_if_abandoned(state_value);
    if (stop.stop_requested()) {
        throw_http_client_wait_failure(wait_status::cancelled, "HTTP client connection pool acquire");
    }
}

task<void> http_client_pool::wait_for_admission(const operation_deadline& acquire_timeout) {
    if (acquire_timeout.expired()) {
        throw_http_client_wait_failure(wait_status::timed_out, "HTTP client connection pool acquire");
    }
    worker_timer_registration deadline_timer;
    if (const auto deadline = acquire_timeout.deadline()) {
        (void)deadline_timer.schedule(worker_, *deadline, [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                admission_signal_.notify();
            }
        });
    }
    co_await admission_signal_.wait();
}

client_alpn http_client_pool::tcp_offer(const http_client_request_storage& request) const noexcept {
    const auto& versions = request.route().versions_;
    if (request.is_upgrade() || !versions.http2_) {
        return client_alpn::http11;
    }
    if (!versions.http1_) {
        return client_alpn::http2;
    }
    return config_.scheme_ == http_scheme::http || prefers_http11_ ? client_alpn::http11 : client_alpn::negotiate;
}

task<http_client_connection*> http_client_pool::acquire_tcp_connection(const http_client_request_storage& request, client_alpn offer, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state_value, request_admission& admission) {
    const auto& route = request.route();
    const bool fresh = request.options_.fresh_connection_;
    const auto reuse_hash = fresh ? std::nullopt : std::optional(transport_route_hash(route.dial_host_, route.dial_port_, route.server_name_));
#ifdef RUVIA_ENABLE_HTTP2
    const bool may_multiplex = offer == client_alpn::http2 || offer == client_alpn::negotiate;
#endif
    const auto wake_admission = +[](void* target) noexcept {
        static_cast<http_client_pool*>(target)->admission_signal_.notify();
    };
    const auto serves_route = [&route, offer](const http_client_connection& candidate) noexcept {
        return candidate.serves(route.dial_host_, route.dial_port_, route.server_name_, offer);
    };
    auto* const selected = co_await await_client_connection_admission<http_client_connection>(
        *this,
        state_value,
        stop,
        acquire_timeout,
        wake_admission,
        [this, &stop, &state_value]() {
        throw_if_admission_ended(stop, state_value);
    },
        [&]() -> http_client_connection* {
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
                if (candidate.protocol_ == http_client_connection::protocol_type::http1 && candidate.connected_ && candidate.http1_operations_ == 0 && (chosen == nullptr || candidate.idle_order() > chosen->idle_order()) && serves_route(candidate)) {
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
            chosen = connections_.emplace(reuse_hash, fresh, ++next_connection_serial_, open_connections_, [&](std::size_t index, std::uint64_t serial) {
                return std::make_unique<http_client_connection>(*this, index, serial, route.dial_host_, route.dial_port_, route.server_name_, route.alias_transport_, offer);
            });
        }
        return chosen;
    },
        [this](const operation_deadline& deadline) {
        return wait_for_admission(deadline);
    });
    claim_connection(*selected, admission);
    co_return selected;
}

task<void> http_client_pool::execute_tcp_request(const http_client_request_storage& request, client_exchange_deadline_tracker& deadlines, stop_token stop, http_client_response_state& state_value, request_admission& admission) {
    auto& ex = *state_value.exchange_control();
    auto offer = tcp_offer(request);
    for (;;) {
        auto& connection = *(co_await acquire_tcp_connection(request, offer, deadlines.active_deadline(), stop, state_value, admission));
        const connection_use_guard use(*this, connection, request.options_.fresh_connection_);
        ex.connection_index_ = connection.index();
        ex.connection_serial_ = connection.serial();
        std::optional<std::uint64_t> connected_http1_generation;
#ifdef RUVIA_ENABLE_HTTP2
        auto result = http2_exchange_result::use_http1;
        if (connection.protocol_ == http_client_connection::protocol_type::http2) {
            result = co_await connection.execute_http2(request, deadlines, stop, state_value);
            connected_http1_generation = connection.generation_;
        }
        if (result == http2_exchange_result::use_http1) {
#endif
            if (co_await execute_http1(connection, request, deadlines, stop, state_value, connected_http1_generation)) {
                co_return;
            }
#ifdef RUVIA_ENABLE_HTTP2
            result = co_await connection.execute_http2(request, deadlines, stop, state_value);
        }
        switch (result) {
            case http2_exchange_result::complete:
                co_return;
            case http2_exchange_result::use_http1:
                if (prefers_http11() && co_await execute_http1(connection, request, deadlines, stop, state_value, connection.generation_)) {
                    co_return;
                }
                throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "upstream renegotiated the protocol repeatedly");
            case http2_exchange_result::extended_connect_unavailable:
                prepare_websocket_fallback(request, offer == client_alpn::negotiate, ex, deadlines);
                offer = client_alpn::http11;
                break;
        }
#endif
    }
}

task<bool> http_client_pool::execute_http1(http_client_connection& connection_value, const http_client_request_storage& request, client_exchange_deadline_tracker& deadlines, stop_token stop_token_value, http_client_response_state& state_value, std::optional<std::uint64_t> connected_http1_generation) {
    const bool must_buffer = connection_value.http1_operations_ != 0;
    if (must_buffer && requests_buffered_ >= config_.max_buffered_requests_) {
        throw http_client_error(make_error_code(http_client_errc::queue_full), "HTTP client request buffer is full");
    }
    ++connection_value.http1_operations_;
    if (must_buffer) {
        --requests_in_flight_;
        ++requests_buffered_;
    }
    struct http1_operation final {
        http_client_pool& pool_;
        http_client_connection& connection_;
        bool buffered_;
        ~http1_operation() {
            if (buffered_) {
                --pool_.requests_buffered_;
                ++pool_.requests_in_flight_;
            }
            if (connection_.http1_operations_ == 0) {
                std::terminate();
            }
            --connection_.http1_operations_;
        }
    } operation{*this, connection_value, must_buffer};
    const auto acquired = co_await connection_value.http1_scheduler_.acquire({.timeout_ = deadlines.active_deadline().timeout(), .stop_token_ = stop_token_value});
    if (!acquired.has_value()) {
        throw_http_client_wait_failure(acquired.status(), "HTTP/1 connection acquire");
    }
    const auto slot = acquired.value();
    if (operation.buffered_) {
        --requests_buffered_;
        ++requests_in_flight_;
        operation.buffered_ = false;
    }
    const pool_lease_guard release(connection_value.http1_scheduler_, slot);

    throw_if_abandoned(state_value);
    if (connection_value.protocol_ == http_client_connection::protocol_type::http2) {
        co_return false;
    }
    try {
        bool reused_http1 = false;
        if (!connection_value.connected_ || connected_http1_generation != connection_value.generation_) {
            reused_http1 = co_await connection_value.ensure_connected(deadlines, stop_token_value, state_value);
        }
        if (connection_value.protocol_ == http_client_connection::protocol_type::http2) {
            co_return false;
        }
        bool retried = false;
        for (;;) {
            std::exception_ptr failure;
            try {
                connection_value.capture_connection_info(state_value, reused_http1);
                http1_client_exchange exchange(*this, connection_value);
                co_await exchange.run(request, deadlines, stop_token_value, state_value);
            } catch (...) {
                failure = std::current_exception();
            }
            if (failure == nullptr) {
                connection_value.begin_idle();
                co_return true;
            }
            if (retried || !reused_http1 || !can_retry_reused_connection_request(http_client_failure_code(failure), request, state_value)) {
                std::rethrow_exception(failure);
            }
            connection_value.close();
            connection_value.retain_idle_buffers();
            state_value.exchange_control()->prepare_retry();
            retried = true;
            reused_http1 = false;
            deadlines.begin_acquire();
            (void)co_await connection_value.ensure_connected(deadlines, stop_token_value, state_value);
            if (connection_value.protocol_ == http_client_connection::protocol_type::http2) {
                co_return false;
            }
        }
    } catch (...) {
        if (connection_value.protocol_ != http_client_connection::protocol_type::http2) {
            connection_value.close();
            connection_value.retain_idle_buffers();
        }
        throw;
    }
}

void http_client_pool::abandon_response(http_client_response_state& state_value, bool malformed) noexcept {
    if (state_value.flags_.abandoned_) {
        return;
    }
    state_value.flags_.abandoned_ = true;
    state_value.request_informational_stop();
    const auto* ex = state_value.exchange_control();
    switch (state_value.transport()) {
        case http_client_response_transport::http2:
#ifdef RUVIA_ENABLE_HTTP2
            if (auto* const found = find_connection(state_value)) {
                const auto error = malformed ? http2_error_code::protocol_error : http2_error_code::cancel;
                auto& conn = *found;
                auto& attempt = state_value.attempt();
                if (conn.generation_ == attempt.connection_generation_ && malformed && attempt.stream_id_ != 0) {
                    conn.http2_.submit_reset(attempt.stream_id_, error);
                }
                if (attempt.http2_stream_ != nullptr) {
                    conn.cancel_http2_stream(*attempt.http2_stream_, client_abort_reason::cancelled, error);
                }
                conn.http2_.state_signal().notify();
            }
#endif
            break;
        case http_client_response_transport::http3:
#ifdef RUVIA_ENABLE_HTTP3
            if (auto* const conn = find_http3_connection(state_value)) {
                conn->abandon(state_value, malformed);
            } else if (ex != nullptr && ex->cancellation_ticket_ != 0) {
                cancel_operation_by_id(ex->cancellation_ticket_);
            }
#endif
            break;
        case http_client_response_transport::unassigned:
        case http_client_response_transport::http1:
            if (ex != nullptr && ex->cancellation_ticket_ != 0) {
                cancel_operation_by_id(ex->cancellation_ticket_);
            } else if (auto* const conn = find_connection(state_value); conn != nullptr && conn->http1_response_ == &state_value) {
                conn->close();
            }
            break;
    }
#if !defined(RUVIA_ENABLE_HTTP2) && !defined(RUVIA_ENABLE_HTTP3)
    (void)malformed;
#endif
    if (auto* output = state_value.output()) {
        output->stop();
    }
    state_value.notify_producer_space();
}

void http_client_pool::release_response_data(http_client_response_state& state_value) noexcept {
#ifdef RUVIA_ENABLE_HTTP3
    if (state_value.transport() == http_client_response_transport::http3) {
        if (auto* const conn = find_http3_connection(state_value)) {
            conn->release_response_credit(state_value);
        } else {
            state_value.attempt().release_data_credit();
        }
        return;
    }
#endif
#ifdef RUVIA_ENABLE_HTTP2
    if (state_value.transport() == http_client_response_transport::http2) {
        if (auto* const conn = find_connection(state_value)) {
            conn->release_response_data(state_value);
        } else {
            state_value.attempt().release_data_credit();
        }
    }
#else
    (void)state_value;
#endif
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

task<http3_client_connection*> http_client_pool::acquire_http3_connection(std::string_view host, std::uint16_t port, std::string_view server_name, bool fresh, const operation_deadline& acquire_timeout, const stop_token& stop, http_client_response_state& state) {
    const auto reuse_hash = fresh ? std::nullopt : std::optional(transport_route_hash(host, port, server_name));
    const auto wake_admission = +[](void* target) noexcept {
        static_cast<http_client_pool*>(target)->admission_signal_.notify();
    };
    co_return co_await await_client_connection_admission<http3_client_connection>(
        *this,
        state,
        stop,
        acquire_timeout,
        wake_admission,
        [this, &stop, &state]() {
        throw_if_admission_ended(stop, state);
    },
        [&]() -> http3_client_connection* {
        http3_client_connection* selected = nullptr;
        if (reuse_hash) {
            http3_connections_.for_each_route(*reuse_hash, [&](http3_client_connection& owner) noexcept {
                if (owner.serves(host, port, server_name) && (owner.available() != 0 || owner.admits_connecting_request())) {
                    selected = &owner;
                    return false;
                }
                return true;
            });
        }
        if (selected == nullptr && admits_new_connection()) {
            if (!http3_tls_) {
                http3_tls_ = std::make_unique<http3_client_tls>(*this);
            }
            start_reclaimer();
            selected = http3_connections_.emplace(reuse_hash, fresh, ++next_connection_serial_, open_connections_, [&](std::size_t index, std::uint64_t serial) {
                return std::make_unique<http3_client_connection>(*this, *http3_tls_, index, serial, host, port, server_name);
            });
        }
        return selected;
    },
        [this](const operation_deadline& deadline) {
        return wait_for_admission(deadline);
    });
}

task<bool> http_client_pool::execute_http3(const http_client_request_storage& request, client_exchange_deadline_tracker& deadlines, stop_token stop, http_client_response_state& state, request_admission& admission) {
    require_open();
    const auto& route = request.route();
    const auto& versions = route.versions_;
    if (!versions.http3_) {
        co_return false;
    }
    const bool required = !versions.http1_ && !versions.http2_;
    std::string alternative_host;
    std::string alt_used_with_port;
    std::string_view alt_used;
    std::string_view host;
    std::uint16_t port = 0;
    if (required) {
        host = route.dial_host_;
        port = route.dial_port_;
    } else {
        if (request.is_upgrade()) {
            co_return false;
        }
        auto alternative = advertisement_inbox_.select_alt_svc(route);
        if (!alternative) {
            co_return false;
        }
        alternative_host = std::move(alternative->advertised_host_);
        host = http_client_alt_svc_dial_host(alternative_host, route.dial_host_);
        port = alternative->port_;
        const auto advertised_host = alternative_host.empty() ? route.origin_.host() : std::string_view(alternative_host);
        if (std::ranges::none_of(request.headers(), [](const http_header& field) {
            return http_ascii_equals_ignore_case(field.name(), "alt-used");
        })) {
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
    const bool fresh = request.options_.fresh_connection_;
    auto* const selected = co_await acquire_http3_connection(host, port, route.server_name_, fresh, deadlines.active_deadline(), stop, state);
    claim_connection(*selected, admission);
    const connection_use_guard use(*this, *selected, fresh);
    switch (co_await selected->execute(request, !required, alt_used, deadlines, stop, state)) {
        case http3_exchange_result::complete:
            co_return true;
        case http3_exchange_result::alternative_failed:
            advertisement_inbox_.mark_alt_svc_broken(route, host, port);
            deadlines.begin_acquire();
            break;
        case http3_exchange_result::extended_connect_unavailable:
            prepare_websocket_fallback(request, !required, *state.exchange_control(), deadlines);
            break;
    }
    co_return false;
}

task<std::optional<http_tunnel_input>> http_client_pool::read_http3_tunnel_input(http_client_response pin, operation_options operation) {
    auto& state = *pin.state_;
    auto lane = acquire_lane(state.flags_.body_operation_active_, "HTTP/3 tunnel input is already active");
    const http_client_operation_interruption interruption(state, http_client_operation_lane::read, operation);
    for (;;) {
        state.release_consumed_body_prefix();
        if (state.body_.offset_ < state.body_.buffered_.size()) {
            http_tunnel_input result{state.body_.buffered_.take_string_from(state.body_.offset_), false};
            state.body_.offset_ = 0;
            state.shrink_body_in_flight();
            state.notify_producer_space();
            co_return result;
        }
        if (state.body_.pending_offset_ < state.body_.pending_.size()) {
            http_tunnel_input result{state.body_.pending_.take_string_from(state.body_.pending_offset_), false};
            state.body_.pending_offset_ = 0;
            state.shrink_body_in_flight();
            if (auto* const pool = state.pool_) {
                pool->release_response_data(state);
            }
            co_return result;
        }
        if (auto* const tunnel = state.tunnel()) {
            if (auto payload = tunnel->take_http3_datagram()) {
                co_return http_tunnel_input{std::move(*payload), true};
            }
        }
        state.rethrow_response_failure();
        if (state.flags_.pool_closed_ || state.flags_.abandoned_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel input closed");
        }
        if (state.receive_complete()) {
            co_return std::nullopt;
        }
        if (state.pool_ == nullptr) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel input closed");
        }
        state.throw_if_read_interrupted();
        co_await state.body_signal_.wait();
    }
}

task<bool> http_client_pool::send_http3_datagram(http_client_response pin, std::string_view payload, operation_options operation) {
    auto& state = *pin.state_;
    auto* const tunnel = state.tunnel();
    if (tunnel == nullptr || !tunnel->accepted_ || state.pool_ == nullptr || state.flags_.pool_closed_ || state.flags_.abandoned_ || tunnel->output_.stopped_ || tunnel->output_.ended_ || tunnel->output_.end_requested_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel output closed");
    }
    auto* const connection_value = state.transport() == http_client_response_transport::http3 ? state.pool_->find_http3_connection(state) : nullptr;
    if (connection_value == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel output closed");
    }
    auto lane = acquire_lane(tunnel->output_.operation_active_, "HTTP/3 tunnel output is already active");
    const http_client_operation_interruption interruption(state, http_client_operation_lane::output, operation);
    try {
        const bool sent = co_await connection_value->send_datagram(state, std::as_bytes(std::span(payload.data(), payload.size())));
        state.throw_if_output_interrupted();
        co_return sent;
    } catch (...) {
        state.throw_if_output_interrupted();
        throw;
    }
}

task<tl::expected<void, http_client_failure>> http_client_pool::migrate_http3(std::shared_ptr<http_client_pool> self, ip_address local_address, std::uint16_t port, operation_options options, stop_token host_stop) {
    try {
        self->require_accepting();
        if (self->closing_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client pool is closed", std::nullopt, nullptr, false);
        }
        const auto timeout = operation_deadline(self->config_.connect_timeout_).constrained_by(options.timeout_);
        const linked_operation_options linked(options, host_stop);
        const stop_token& cancellation = linked.options().stop_token_;
        if (cancellation.stop_requested()) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 migration cancelled", std::nullopt, nullptr, false);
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
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "no active HTTP/3 connection to migrate", std::nullopt, nullptr, false);
        }
        co_return tl::expected<void, http_client_failure>{};
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}
#endif

http_client_worker_limits::http_client_worker_limits(const http_client_worker_config& config) :
    max_idle_http1_(config.max_idle_http1_),
    max_idle_multiplexed_(config.max_idle_multiplexed_),
    max_dns_refreshes_(config.max_concurrent_dns_refreshes_) {
    if (max_dns_refreshes_ == 0) {
        throw std::invalid_argument("HTTP client DNS refresh concurrency must be greater than zero");
    }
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
    throw http_client_error(code, http_client_error_message(code));
}

void throw_http_client_wait_failure(wait_status status, std::string_view operation) {
    switch (status) {
        case wait_status::timed_out:
            throw http_client_error(std::make_error_code(std::errc::timed_out), std::string(operation).append(" timed out"));
        case wait_status::cancelled:
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), std::string(operation).append(" cancelled"));
        case wait_status::closed:
        case wait_status::worker_stopping:
            throw http_client_error(make_error_code(http_client_errc::closing), http_client_error_message(make_error_code(http_client_errc::closing)));
        case wait_status::value:
            break;
    }
    std::terminate();
}

std::optional<std::error_code> http_client_failure_code(const std::exception_ptr& failure) noexcept {
    try {
        std::rethrow_exception(failure);
    } catch (const http_client_error& error) {
        return error.code();
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace ruvia::detail
