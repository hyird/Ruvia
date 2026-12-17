#include "http_client_pool.h"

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

#include "fnv1a.h"
#include "http1_client_exchange.h"
#include "http3_client_connection.h"
#include "http_client_alt_svc.h"
#include "http_client_config_storage.h"
#include "http_client_connection.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/decimal_text.h"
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
    if (state_value.abandoned_) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP request abandoned before transport admission");
    }
}

[[nodiscard]] std::uint64_t transport_route_hash(std::string_view dial_host, std::uint16_t port, std::string_view server_name) noexcept {
    auto hash = fnv1a_offset_basis;
    for (const char ch : server_name.empty() ? dial_host : server_name) {
        hash = fnv1a_accumulate_byte(hash, http_ascii_to_lower(static_cast<unsigned char>(ch)));
    }
    hash = fnv1a_accumulate_byte(hash, static_cast<unsigned char>(port >> 8));
    return fnv1a_accumulate_byte(hash, static_cast<unsigned char>(port));
}

template <typename owner_type>
[[nodiscard]] auto* find_connection_slot(std::vector<owner_type>& owners, const http_client_response_state& state_value) noexcept {
    const auto* ex = state_value.exchange_control();
    if (ex == nullptr || ex->connection_index_ >= owners.size()) {
        return static_cast<typename owner_type::element_type*>(nullptr);
    }
    auto* const connection_value = owners[ex->connection_index_].get();
    return connection_value != nullptr && connection_value->serial() == ex->connection_serial_ ? connection_value : nullptr;
}
}  // namespace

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
    if (auto* ex = response_.exchange_control()) {
        ex->cancellation_ticket_ = guard_.ticket();
    }
}

http_client_response_cancellation::~http_client_response_cancellation() {
    if (auto* ex = response_.exchange_control(); ex != nullptr && ex->cancellation_ticket_ == guard_.ticket()) {
        ex->cancellation_ticket_ = 0;
    }
}

bool can_retry_reused_connection_request(std::optional<std::error_code> failure, const http_client_request_storage& request, const http_client_response_state& response) noexcept {
    return failure == make_error_code(http_client_errc::io_error) && !response.has_output() && is_http_method_idempotent(request.method()) && !response.head_ready_ && response.informational_.empty() && !response.abandoned_;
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
    advertisements_(worker_, config_.advertisements_),
#ifdef RUVIA_ENABLE_HTTP2
    pushes_(),
#endif
    result_budget_domain_(services.result_budget_),
    worker_limits_(services.limits_),
    tls_context_(asio::ssl::context::tls_client),
    cancellation_target_(make_worker_cancellation_target(*this, worker_)),
    background_tasks_(worker_),
    connections_(),
    admission_signal_(worker_),
    reclaim_signal_(worker_),
    dns_changed_(worker_) {
    if (!config_.dial_host_.empty()) {
        require_client_host_lookup(config_.dial_host_, worker_);
    }
    if (config_.scheme_ == http_scheme::https && config_.tls_.trust_store_.has_value()) {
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
    if ((response_memory_ && response_memory_->active()) || !idle_lists_[0].empty() || !idle_lists_[1].empty()) {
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
    for (auto& connection_value : http3_connections_.owners_) {
        if (connection_value) {
            co_await connection_value->join();
        }
    }
#endif
    response_memory_->detach_transport_bindings(*this);
#ifdef RUVIA_ENABLE_HTTP2
    pushes_.clear();
#endif
    advertisements_.retire();
    response_memory_.reset();
    unlink_all_idle();
    {
        auto retired_connections = std::exchange(connections_, {});
#ifdef RUVIA_ENABLE_HTTP3
        auto retired_http3 = std::exchange(http3_connections_, {});
        alt_svc_cache_.clear();
#endif
    }
    dns_addresses_ = {};
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

http_client_stats http_client_pool::stats() const noexcept {
    const std::size_t idle = idle_lists_[0].size() + idle_lists_[1].size();
    return {
        .buffered_requests_ = requests_buffered_,
        .in_flight_requests_ = requests_in_flight_,
        .completed_requests_ = completed_requests_,
        .failed_requests_ = failed_requests_,
        .plaintext_bytes_sent_ = wire_counters_.sent_,
        .plaintext_bytes_received_ = wire_counters_.received_,
        .idle_connections_with_pending_input_ = idle_connections_with_pending_input_,
        .open_connections_ = open_connections_,
        .idle_connections_ = idle,
        .dns_refreshes_ = dns_refreshes_,
        .dropped_advertisements_ = advertisements_.dropped(),
        .received_pushes_ = received_pushes_,
        .rejected_pushes_ = rejected_pushes_,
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
    if (state_value.transport_ == http_client_response_transport::http2) {
        if (auto* connection_value = find_connection(state_value)) {
            connection_value->reprioritize(state_value, priority);
            return;
        }
    }
#endif
#ifdef RUVIA_ENABLE_HTTP3
    if (state_value.transport_ == http_client_response_transport::http3) {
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

#ifdef RUVIA_ENABLE_HTTP2
std::optional<http_client_push> http_client_pool::next_push() {
    if (!worker_.is_current()) {
        throw std::logic_error("push requires its owner worker");
    }
    if (pushes_.empty()) {
        return std::nullopt;
    }
    auto result_value = std::move(pushes_.front());
    pushes_.pop_front();
    return result_value;
}
#endif

void http_client_pool::spawn_request(http_client_request_storage request, operation_options options, http_client_response_state& state_value) {
    state_value.buffered_limit_ = config_.max_response_bytes_;
    state_value.decode_content_ = request.options_.decode_content_.value_or(config_.decode_content_);
    auto& ex = state_value.ensure_exchange_control();
    ex.max_decompression_ratio_ = config_.max_decompression_ratio_;
    ex.max_decompressed_response_bytes_ = config_.max_decompressed_response_bytes_;
    const auto* tunnel = state_value.tunnel();
    ex.timeouts_ = {
        .connect_ = detail::constrain_http_client_timeout(config_.connect_timeout_, request.options_.timeouts_.connect_),
        .read_ = detail::constrain_http_client_timeout(config_.read_timeout_, request.options_.timeouts_.read_),
        .write_ = detail::constrain_http_client_timeout(config_.write_timeout_, request.options_.timeouts_.write_),
        .acquire_ = detail::constrain_http_client_timeout(config_.acquire_timeout_, request.options_.timeouts_.acquire_),
        .tunnel_idle_ = tunnel != nullptr ? tunnel->config_.idle_timeout_ : std::nullopt,
        .websocket_ = request.websocket() != nullptr,
    };
    ex.informational_callback_ = request.informational_;
    background_tasks_.spawn(execute_into(std::move(request), std::move(options), &state_value));
}

task<tl::expected<http_client_tunnel_result, http_client_failure>> http_client_pool::open_tunnel(http_client_request_storage request, std::vector<http_header> headers, http_client_tunnel_config config, operation_options options) {
    try {
        require_accepting();
        http_client_response response(*this);
        auto& state_value = *response.state_;
        auto& tunnel = state_value.emplace_tunnel_mode(config, request.udp_tunnel());
        tunnel.request_headers_ = std::move(headers);
        spawn_request(std::move(request), std::move(options), state_value);
        co_await state_value.await_head("CONNECT handshake failed");
        std::vector<http_header>{}.swap(tunnel.request_headers_);
        if (tunnel.accepted_) {
            co_return http_client_tunnel_result(http_client_tunnel(std::move(response)));
        }
        co_return http_client_tunnel_result(std::move(response));
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

http_client_exchange http_client_pool::open_request(http_client_request_storage request, std::vector<http_header> headers, http_client_upload_config upload, operation_options options, std::unique_ptr<http_client_request> redirect) {
    require_accepting();
    http_client_response response(*this);
    auto& state_value = *response.state_;
    auto& sending = state_value.emplace_upload_mode(upload);
    sending.request_headers_ = std::move(headers);
    sending.redirect_request_ = std::move(redirect);
    spawn_request(std::move(request), std::move(options), state_value);
    return http_client_exchange(std::move(response));
}

task<tl::expected<http_client_response, http_client_failure>> http_client_pool::execute(http_client_request_storage request, std::vector<http_header> headers, operation_options options, std::size_t remaining_redirects) {
    try {
        require_accepting();
        http_client_response response(*this);
        auto& state_value = *response.state_;
        auto& fields = std::get<std::vector<http_header>>(state_value.mode_);
        fields = std::move(headers);
        spawn_request(std::move(request), std::move(options), state_value);
        co_await state_value.await_head("HTTP client request failed before the response head");
        if (remaining_redirects == 0) {
            std::vector<http_header>{}.swap(fields);
        }
        co_return response;
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

task<void> http_client_pool::execute_into(http_client_request_storage request, operation_options options, http_client_response_state* state_value) {
    http_client_response keep_alive(state_value);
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
        auto& ex = state_value->ensure_exchange_control();
        struct route_binding final {
            http_client_response_state& state_;
            ~route_binding() {
                if (auto* current_ex = state_.exchange_control()) {
                    current_ex->route_ = nullptr;
                }
            }
        } route_binding_value{*state_value};
        ex.route_ = &request.route();
        const auto timeout = operation_deadline(options.timeout_).constrained_by(config_.request_timeout_);
        if (auto* upload = state_value->upload()) {
            upload->redirect_deadline_ = timeout;
        }
        std::optional<linked_operation_options> linked_without_dns;
        std::optional<linked_operation_options> linked_with_dns;
        if (request.informational_) {
            linked_with_dns.emplace(options, request.host_stop(), dns_stop_.token());
        } else {
            linked_without_dns.emplace(options, request.host_stop());
        }
        const stop_token& cancellation = linked_with_dns ? linked_with_dns->options().stop_token_ : linked_without_dns->options().stop_token_;
        ex.informational_stop_ = cancellation;
        client_exchange_deadline_tracker deadlines(timeout, ex.timeouts_);
        const auto acquire_timeout = deadlines.begin_acquire();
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
            const auto& versions = request.route().versions_;
            if (request.is_upgrade() && !versions.http1_) {
                throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP Upgrade requires HTTP/1.1");
            }
#ifdef RUVIA_ENABLE_HTTP3
            const bool try_http3 = versions.http3_ && ((!versions.http1_ && !versions.http2_) || (!request.is_upgrade() && !alt_svc_cache_.empty()));
            if (!try_http3 || !co_await execute_http3(request, deadlines, acquire_timeout, cancellation, *state_value, admission)) {
#endif
                co_await execute_tcp_request(request, deadlines, acquire_timeout, cancellation, *state_value, admission);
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
        if (auto* upload = state_value->upload(); upload && !state_value->head_ready_) {
            std::vector<http_header>{}.swap(upload->request_headers_);
        }
        if (auto* upload = state_value->upload(); state_value->complete_ && upload && !state_value->failure_) {
            if (!upload->failure_) {
                upload->failure_ = failure;
            }
        } else {
            state_value->discard_failed_encoded_response();
            state_value->failure_ = failure;
        }
    }
    state_value->complete_ = true;
    if (auto* output = state_value->output()) {
        output->stop();
    }
    state_value->finish_exchange_control();
    state_value->head_signal_.notify();
    state_value->body_signal_.notify();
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
    for (const auto& owner : connections_.owners_) {
        if (owner && predicate(*owner)) {
            return true;
        }
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (const auto& owner : http3_connections_.owners_) {
        if (owner && predicate(*owner)) {
            return true;
        }
    }
#endif
    return false;
}

template <typename connection_type>
bool http_client_pool::reclaim_connection_slots(connection_slots<connection_type>& slots) noexcept {
    auto& owners = slots.owners_;
    bool reclaimed = false;
    for (std::size_t index = 0; index < owners.size(); ++index) {
        auto& owner = owners[index];
        if (owner && owner->reclaimable()) {
            unlink_idle(owner->idle_node_);
            owner.reset();
            slots.first_free_ = (std::min)(slots.first_free_, index);
            --open_connections_;
            reclaimed = true;
        }
    }
    if (reclaimed) {
        std::erase_if(slots.routes_, [&owners](const route_slot& slot) noexcept {
            return !owners[slot.index_];
        });
    }
    while (!owners.empty() && !owners.back()) {
        owners.pop_back();
    }
    return reclaimed;
}

template <typename connection_type, typename factory_type>
connection_type* http_client_pool::emplace_connection_slot(connection_slots<connection_type>& slots, std::optional<std::uint64_t> reuse_hash, factory_type&& factory) {
    start_reclaimer();
    auto& owners = slots.owners_;
    auto index = slots.first_free_;
    while (index < owners.size() && owners[index]) {
        ++index;
    }
    if (index == owners.size()) {
        owners.emplace_back();
    }
    auto owner = factory(index, ++next_connection_serial_);
    if (reuse_hash) {
        const auto position = std::ranges::upper_bound(slots.routes_, *reuse_hash, {}, &route_slot::hash_);
        slots.routes_.insert(position, route_slot{*reuse_hash, index});
    }
    owners[index] = std::move(owner);
    slots.first_free_ = index + 1;
    ++open_connections_;
    return owners[index].get();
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
    return find_connection_slot(connections_.owners_, state_value);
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
    bool reclaimed = reclaim_connection_slots(connections_);
#ifdef RUVIA_ENABLE_HTTP3
    reclaimed = reclaim_connection_slots(http3_connections_) || reclaimed;
#endif
    if (reclaimed) {
        admission_signal_.notify();
    }
}

void http_client_pool::link_idle(http_client_idle_node& node, http_client_idle_kind kind) noexcept {
    if (closing_) {
        return;
    }
    if (node.linked_) {
        unlink_idle(node);
    }
    node.kind_ = kind;
    node.order_ = worker_limits_->next_idle_order();
    node.linked_ = true;
    idle_lists_[static_cast<std::size_t>(kind)].push_back(node);
    worker_limits_->link_idle(node);
    enforce_idle_limits();
}

void http_client_pool::unlink_idle(http_client_idle_node& node) noexcept {
    if (!node.linked_) {
        node.order_ = 0;
        return;
    }
    idle_lists_[static_cast<std::size_t>(node.kind_)].erase(node);
    worker_limits_->unlink_idle(node);
    node.linked_ = false;
    node.order_ = 0;
}

void http_client_pool::evict_idle_node(http_client_idle_node& node) noexcept {
    unlink_idle(node);
    node.evict_(node.owner_);
}

void http_client_pool::unlink_all_idle() noexcept {
    for (auto& list : idle_lists_) {
        while (auto* node = list.front()) {
            unlink_idle(*node);
        }
    }
}

void http_client_pool::enforce_idle_limits() noexcept {
    const auto& limits = config_.connection_limits_;
    while (idle_lists_[0].size() > limits.max_idle_http1_) {
        evict_idle_node(*idle_lists_[0].front());
    }
    while (idle_lists_[1].size() > limits.max_idle_multiplexed_) {
        evict_idle_node(*idle_lists_[1].front());
    }
    worker_limits_->enforce_idle_limits();
}

bool http_client_pool::close_least_recent_idle(std::optional<http_client_idle_kind> kind) noexcept {
    if (kind.has_value()) {
        auto* const victim = idle_lists_[static_cast<std::size_t>(*kind)].front();
        if (victim == nullptr) {
            return false;
        }
        evict_idle_node(*victim);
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
    evict_idle_node(*victim);
    return true;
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

task<http_client_connection*> http_client_pool::acquire_tcp_connection(const http_client_request_storage& request, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state_value, request_admission& admission) {
    const auto& route = request.route();
    const auto offer = tcp_offer(request);
    const bool fresh = request.options_.fresh_connection_;
    const auto reuse_hash = fresh ? std::nullopt : std::optional(transport_route_hash(route.dial_host_, route.dial_port_, route.server_name_));
#ifdef RUVIA_ENABLE_HTTP2
    const bool may_multiplex = offer == client_alpn::http2 || offer == client_alpn::negotiate;
#endif
    const auto wake_admission = +[](void* target) noexcept {
        static_cast<http_client_pool*>(target)->admission_signal_.notify();
    };
    http_client_response_cancellation waiter(*this, state_value, this, wake_admission);
    waiter.arm(stop);
    const auto serves_route = [&route, offer](const http_client_connection& candidate) noexcept {
        return candidate.serves(route.dial_host_, route.dial_port_, route.server_name_, offer);
    };
    for (;;) {
        throw_if_admission_ended(stop, state_value);
        http_client_connection* selected = nullptr;
        http_client_connection* reconnectable = nullptr;
        bool negotiating = false;
        if (reuse_hash) {
            for (const auto& slot : std::ranges::equal_range(connections_.routes_, *reuse_hash, {}, &route_slot::hash_)) {
                auto* const candidate = connections_.owners_[slot.index_].get();
                if (candidate->users_ == 0 && candidate->idle_unconnected()) {
                    if (reconnectable == nullptr && serves_route(*candidate)) {
                        reconnectable = candidate;
                    }
                    continue;
                }
#ifdef RUVIA_ENABLE_HTTP2
                if (candidate->protocol_ == http_client_connection::protocol_type::http2) {
                    if (candidate->available_http2_request_streams() != 0 && serves_route(*candidate)) {
                        selected = candidate;
                        break;
                    }
                    continue;
                }
#endif
                if (candidate->users_ != 0) {
#ifdef RUVIA_ENABLE_HTTP2
                    negotiating = negotiating || (may_multiplex && candidate->protocol_ == http_client_connection::protocol_type::unknown && serves_route(*candidate));
#endif
                    continue;
                }
                // Reuse the most recently idle HTTP/1 connection so older ones age out.
                if (candidate->protocol_ == http_client_connection::protocol_type::http1 && candidate->connected_ && candidate->http1_operations_ == 0 && (selected == nullptr || candidate->idle_order() > selected->idle_order()) && serves_route(*candidate)) {
                    selected = candidate;
                }
            }
        }
        if (selected == nullptr && !negotiating) {
            selected = reconnectable;
        }
        if (selected == nullptr && !negotiating && admits_new_connection()) {
            selected = emplace_connection_slot(connections_, reuse_hash, [&](std::size_t index, std::uint64_t serial) {
                return std::make_unique<http_client_connection>(*this, index, serial, route.dial_host_, route.dial_port_, route.server_name_, route.alias_transport_, offer);
            });
            selected->fresh_ = fresh;
        }
        if (selected != nullptr) {
            claim_connection(*selected, admission);
            co_return selected;
        }
        co_await wait_for_admission(acquire_timeout);
    }
}

task<void> http_client_pool::execute_tcp_request(const http_client_request_storage& request, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state_value, request_admission& admission) {
    auto* const connection_value = co_await acquire_tcp_connection(request, acquire_timeout, stop, state_value, admission);
    const connection_use_guard use(*this, *connection_value, request.options_.fresh_connection_);
    auto& ex = state_value.ensure_exchange_control();
    ex.connection_index_ = connection_value->index();
    ex.connection_serial_ = connection_value->serial();
    auto& connection = *connection_value;
    std::optional<std::uint64_t> connected_http1_generation;
#ifdef RUVIA_ENABLE_HTTP2
    if (connection.protocol_ == http_client_connection::protocol_type::http2) {
        if (co_await connection.execute_http2(request, deadlines, acquire_timeout, stop, state_value)) {
            co_return;
        }
        connected_http1_generation = connection.generation_;
    }
#endif
    if (co_await execute_http1(connection, request, deadlines, acquire_timeout, stop, state_value, connected_http1_generation)) {
        co_return;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (co_await connection.execute_http2(request, deadlines, acquire_timeout, stop, state_value)) {
        co_return;
    }
    if (!prefers_http11() || !co_await execute_http1(connection, request, deadlines, acquire_timeout, stop, state_value, connection.generation_)) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "upstream renegotiated the protocol repeatedly");
    }
#endif
}

task<bool> http_client_pool::execute_http1(http_client_connection& connection_value, const http_client_request_storage& request, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& state_value, std::optional<std::uint64_t> connected_http1_generation) {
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
    const auto acquired = co_await connection_value.http1_scheduler_.acquire({.timeout_ = acquire_timeout.timeout(), .stop_token_ = stop_token_value});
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
        client_exchange_deadline_tracker attempt_deadlines = deadlines;
        bool reused_http1 = false;
        if (!connection_value.connected_ || connected_http1_generation != connection_value.generation_) {
            reused_http1 = co_await connection_value.ensure_connected(attempt_deadlines, acquire_timeout, stop_token_value, state_value);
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
                co_await exchange.run(request, attempt_deadlines, stop_token_value, state_value);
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
            state_value.reset_for_retry();
            retried = true;
            reused_http1 = false;
            attempt_deadlines = deadlines;
            const auto retry_acquire = attempt_deadlines.begin_acquire();
            (void)co_await connection_value.ensure_connected(attempt_deadlines, retry_acquire, stop_token_value, state_value);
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
    if (state_value.abandoned_) {
        return;
    }
    state_value.abandoned_ = true;
    state_value.request_informational_stop();
    const auto* ex = state_value.exchange_control();
    switch (state_value.transport_) {
        case http_client_response_transport::http2:
#ifdef RUVIA_ENABLE_HTTP2
            if (auto* const found = find_connection(state_value); found != nullptr && ex != nullptr) {
                const auto error = malformed ? http2_error_code::protocol_error : http2_error_code::cancel;
                auto& conn = *found;
                if (conn.generation_ == ex->connection_generation_ && error == http2_error_code::protocol_error && ex->stream_id_ != 0) {
                    conn.http2_.submit_reset(ex->stream_id_, error);
                }
                if (ex->http2_stream_ != nullptr && ex->http2_stream_->state_ == &state_value) {
                    conn.cancel_http2_stream(*ex->http2_stream_, client_abort_reason::cancelled, error);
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
    state_value.space_signal_.notify();
}

void http_client_pool::release_response_data(http_client_response_state& state_value) noexcept {
#ifdef RUVIA_ENABLE_HTTP3
    if (state_value.transport_ == http_client_response_transport::http3) {
        if (auto* const conn = find_http3_connection(state_value)) {
            conn->release_response_credit(state_value);
        } else {
            state_value.data_credit_.reset();
        }
        return;
    }
#endif
#ifdef RUVIA_ENABLE_HTTP2
    if (auto* const conn = find_connection(state_value)) {
        conn->release_response_data(state_value);
    } else {
        state_value.data_credit_.reset();
    }
#else
    (void)state_value;
#endif
}

#ifdef RUVIA_ENABLE_HTTP3
bool http_client_pool::can_observe_alt_svc(const http_client_route& route) const noexcept {
    return config_.scheme_ == http_scheme::https && (config_.versions_.http3_ || route.versions_.http3_) && (route.versions_.http1_ || route.versions_.http2_);
}
#endif

void http_client_pool::observe_alt_svc(const http_client_route& route, const http_header_range_view& fields, std::optional<std::time_t> request_time) {
#ifdef RUVIA_ENABLE_HTTP3
    if (!can_observe_alt_svc(route)) {
        return;
    }
    alt_svc_cache_.observe(route, fields, config_.http3_.max_alt_svc_entries_, request_time);
#else
    (void)route;
    (void)fields;
    (void)request_time;
#endif
}

#ifdef RUVIA_ENABLE_HTTP3
http3_client_connection* http_client_pool::find_http3_connection(const http_client_response_state& state_value) noexcept {
    return find_connection_slot(http3_connections_.owners_, state_value);
}

task<bool> http_client_pool::execute_http3(const http_client_request_storage& request, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state, request_admission& admission) {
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
        auto alternative = alt_svc_cache_.select(route);
        if (!alternative) {
            co_return false;
        }
        alternative_host = std::move(alternative->advertised_host_);
        host = http_client_alt_svc_dial_host(alternative_host, route.dial_host_);
        port = alternative->port_;
        const auto advertised_host = alternative_host.empty() ? route.origin_.host() : std::string_view(alternative_host);
        if (std::ranges::none_of(state.request_headers(), [](const http_header& field) {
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
    const auto reuse_hash = fresh ? std::nullopt : std::optional(transport_route_hash(host, port, route.server_name_));
    http3_client_connection* selected = nullptr;
    {
        const auto wake_admission = +[](void* target) noexcept {
            static_cast<http_client_pool*>(target)->admission_signal_.notify();
        };
        http_client_response_cancellation waiter(*this, state, this, wake_admission);
        waiter.arm(stop);
        for (;;) {
            throw_if_admission_ended(stop, state);
            if (reuse_hash) {
                for (const auto& slot : std::ranges::equal_range(http3_connections_.routes_, *reuse_hash, {}, &route_slot::hash_)) {
                    auto* const owner = http3_connections_.owners_[slot.index_].get();
                    if (owner->serves(host, port, route.server_name_) && (owner->available() != 0 || owner->connecting())) {
                        selected = owner;
                        break;
                    }
                }
            }
            if (selected == nullptr && admits_new_connection()) {
                if (!http3_tls_) {
                    http3_tls_ = std::make_unique<http3_client_tls>(*this);
                }
                selected = emplace_connection_slot(http3_connections_, reuse_hash, [&](std::size_t index, std::uint64_t serial) {
                    return std::make_unique<http3_client_connection>(*this, *http3_tls_, index, serial, host, port, route.server_name_);
                });
            }
            if (selected != nullptr) {
                break;
            }
            co_await wait_for_admission(acquire_timeout);
        }
    }
    claim_connection(*selected, admission);
    const connection_use_guard use(*this, *selected, fresh);
    const auto used = co_await selected->execute(request, !required, alt_used, deadlines, acquire_timeout, stop, state);
    if (!used) {
        alt_svc_cache_.mark_broken(route, host, port);
    }
    co_return used;
}

task<std::optional<http_tunnel_input>> http_client_pool::read_http3_tunnel_input(http_client_response pin, operation_options operation) {
    auto& state = *pin.state_;
    auto lane = acquire_lane(state.body_operation_active_, "HTTP/3 tunnel input is already active");
    const http_client_operation_interruption interruption(state, http_client_operation_lane::read, operation);
    for (;;) {
        state.release_consumed_body_prefix();
        if (state.offset_ < state.buffered_.size()) {
            http_tunnel_input result{state.buffered_.take_string_from(state.offset_), false};
            state.offset_ = 0;
            state.shrink_body_in_flight();
            state.notify_producer_space();
            co_return result;
        }
        if (state.pending_offset_ < state.pending_.size()) {
            http_tunnel_input result{state.pending_.take_string_from(state.pending_offset_), false};
            state.pending_offset_ = 0;
            state.shrink_body_in_flight();
            if (auto* const pool = state.pool_) {
                pool->release_response_data(state);
            } else {
                state.data_credit_.reset();
            }
            co_return result;
        }
        if (auto* const tunnel = state.tunnel()) {
            if (auto payload = tunnel->take_http3_datagram()) {
                co_return http_tunnel_input{std::move(*payload), true};
            }
        }
        state.rethrow_response_failure();
        if (state.pool_closed_ || state.abandoned_) {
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
    if (tunnel == nullptr || !tunnel->accepted_ || state.pool_ == nullptr || state.pool_closed_ || state.abandoned_ || tunnel->output_.stopped_ || tunnel->output_.ended_ || tunnel->output_.end_requested_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel output closed");
    }
    auto* const connection_value = state.transport_ == http_client_response_transport::http3 ? state.pool_->find_http3_connection(state) : nullptr;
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
        const auto& owners = self->http3_connections_.owners_;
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
}  // namespace ruvia::detail
