#include "http_client_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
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
#include "http_client_config_storage.h"
#include "http_client_connection.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/decimal_text.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/failure_report.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/operation_interrupt.h"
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

[[nodiscard]] bool is_primary_dial(const http_client_config_storage& config, std::string_view host, std::uint16_t port) noexcept {
    return port == config.dial_port_ && http_ascii_equals_ignore_case(host, config.dial_host_);
}

[[nodiscard]] std::string_view connection_dial_host(const http_client_connection& connection) noexcept {
    return connection.transport_.endpoint().host_;
}

[[nodiscard]] std::uint16_t connection_dial_port(const http_client_connection& connection) noexcept {
    return connection.transport_.endpoint().port_.value();
}

[[nodiscard]] std::optional<asio::ip::tcp::endpoint> connection_peer_endpoint(const http_client_connection& connection) noexcept {
    return connection.connected_ ? std::optional(connection.transport_.peer_endpoint()) : std::nullopt;
}

[[nodiscard]] bool connection_is_live(const http_client_connection& connection) noexcept {
    return connection.connected_ || connection.users_ != 0;
}

#ifdef RUVIA_ENABLE_HTTP3
[[nodiscard]] std::string_view connection_dial_host(const http3_client_connection& connection) noexcept {
    return connection.route().host_;
}

[[nodiscard]] std::uint16_t connection_dial_port(const http3_client_connection& connection) noexcept {
    return connection.route().port_;
}

[[nodiscard]] std::optional<asio::ip::tcp::endpoint> connection_peer_endpoint(const http3_client_connection& connection) noexcept {
    const auto peer = connection.peer_endpoint();
    return peer ? std::optional(asio::ip::tcp::endpoint(peer->address(), peer->port())) : std::nullopt;
}

[[nodiscard]] bool connection_is_live(const http3_client_connection& connection) noexcept {
    return connection.connection_id() != 0 || connection.users_ != 0;
}

constexpr std::chrono::minutes alternative_service_retry_delay{5};

[[nodiscard]] std::string_view alt_svc_authority_text(std::string_view field, std::string& decoded) {
    if (field.find('\\') == std::string_view::npos) {
        return is_http_quoted_string(field) ? field.substr(1, field.size() - 2) : std::string_view{};
    }
    http_quoted_string_cursor cursor(field);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        decoded.push_back(static_cast<char>(byte));
    }
    return cursor.closed() && cursor.consumed() == field.size() ? std::string_view(decoded) : std::string_view{};
}

[[nodiscard]] std::optional<std::uint64_t> parse_alt_svc_max_age(std::string_view field) noexcept {
    if (!field.starts_with('"')) {
        return parse_saturating_decimal(field);
    }
    http_quoted_string_cursor cursor(field);
    unsigned char byte = 0;
    if (!cursor.next(byte)) {
        return std::nullopt;
    }
    std::uint64_t age = 0;
    do {
        if (byte < '0' || byte > '9') {
            return std::nullopt;
        }
        age = accumulate_decimal_digit(age, static_cast<unsigned>(byte - '0'));
    } while (cursor.next(byte));
    return cursor.closed() && cursor.consumed() == field.size() ? std::optional(age) : std::nullopt;
}

[[nodiscard]] std::string_view alt_svc_dial_host(std::string_view advertised_host, std::string_view origin_dial_host) noexcept {
    if (advertised_host.empty()) {
        return origin_dial_host;
    }
    return advertised_host.starts_with('[') ? advertised_host.substr(1, advertised_host.size() - 2) : advertised_host;
}
#endif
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
    policy_(config_),
    advertisements_(worker_, config_.advertisements_),
    pushes_(),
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
    static std::atomic<std::uint64_t> next{0};
    const auto id = next.fetch_add(1, std::memory_order_relaxed) + 1;
    if (id == 0) {
        std::terminate();
    }
    return id;
}

std::vector<http_client_endpoint_address> http_client_pool::dns_snapshot() const {
    std::vector<http_client_endpoint_address> result;
    const auto append = [&result](const asio::ip::tcp::endpoint& endpoint) {
        result.emplace_back(to_ip_address(endpoint.address()).normalized_ipv4(), endpoint.port());
    };
    if (dns_addresses_.literal_) {
        append(*dns_addresses_.literal_);
    } else {
        result.reserve(dns_addresses_.addresses_.size());
        for (const auto& address : dns_addresses_.addresses_) {
            append(address.endpoint());
        }
    }
    return result;
}

void http_client_pool::validate_addresses(const dns_resolve_result& result) const {
    if (!config_.address_validator_) {
        return;
    }
    const auto validate = [this](const asio::ip::tcp::endpoint& endpoint) {
        if (!(*config_.address_validator_)(to_ip_address(endpoint.address()).normalized_ipv4(), port_number(endpoint.port()))) {
            throw http_client_error(make_error_code(http_client_errc::resolve_failed), "HTTP dial address rejected");
        }
    };
    if (result.literal_) {
        validate(*result.literal_);
    } else {
        for (const auto& address : result.addresses_) {
            validate(address.endpoint());
        }
    }
}

void http_client_pool::install_addresses(dns_resolve_result result, dns_update_policy policy) {
    validate_addresses(result);
    if (result.error_ || (!result.literal_ && result.addresses_.empty())) {
        throw http_client_error(make_error_code(http_client_errc::resolve_failed), "HTTP DNS resolution failed");
    }
    const bool had_addresses = dns_addresses_.literal_.has_value() || !dns_addresses_.addresses_.empty();
    const bool changed = dns_addresses_.literal_ != result.literal_ || !std::equal(dns_addresses_.addresses_.begin(), dns_addresses_.addresses_.end(), result.addresses_.begin(), result.addresses_.end(), [](const auto& left, const auto& right) {
        return left.endpoint() == right.endpoint();
    });
    dns_addresses_ = std::move(result);
    ++dns_revision_;
    if (had_addresses && changed) {
        if (policy == dns_update_policy::retire_missing) {
            retire_unresolved(config_.dial_host_, config_.dial_port_, dns_addresses_);
        } else {
            for_each_connection([this](auto& connection) noexcept {
                if (is_primary_dial(config_, connection_dial_host(connection), connection_dial_port(connection))) {
                    connection.retire_addresses();
                }
            });
        }
#ifdef RUVIA_ENABLE_HTTP3
        if (http3_tls_) {
            http3_tls_->forget_endpoints();
        }
#endif
    }
}

void http_client_pool::update_dns(std::span<const http_client_endpoint_address> addresses) {
    require_accepting();
    require_fixed_dial();
    if (closing_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client pool is closed");
    }
    if (addresses.empty()) {
        throw std::invalid_argument("HTTP DNS snapshot must not be empty");
    }
    const auto endpoint_from_address = [](const http_client_endpoint_address& value) {
        const auto port = value.port_.value();
        if (port == 0) {
            throw std::invalid_argument("HTTP DNS snapshot requires numeric addresses and positive ports");
        }
        return asio::ip::tcp::endpoint(to_asio_address(value.ip_), port);
    };
    const auto first = endpoint_from_address(addresses.front());
    std::vector<asio::ip::tcp::endpoint> endpoints;
    for (const auto& value : addresses.subspan(1)) {
        const auto endpoint = endpoint_from_address(value);
        if (endpoints.empty()) {
            if (endpoint == first) {
                continue;
            }
            endpoints.reserve(addresses.size());
            endpoints.push_back(first);
        } else if (std::ranges::find(endpoints, endpoint) != endpoints.end()) {
            continue;
        }
        endpoints.push_back(endpoint);
    }
    dns_resolve_result result;
    if (endpoints.empty()) {
        result.literal_ = first;
    } else {
        result.addresses_ = asio::ip::tcp::resolver::results_type::create(endpoints.begin(), endpoints.end(), "", "");
    }
    install_addresses(std::move(result));
}

task<dns_resolve_result> http_client_pool::resolve_addresses(std::string_view host, port_number port, dns_resolver& resolver, const operation_deadline& timeout) {
    const bool primary = is_primary_dial(config_, host, port.value());
    if (primary && (dns_addresses_.literal_ || !dns_addresses_.addresses_.empty())) {
        validate_addresses(dns_addresses_);
        co_return dns_addresses_;
    }
    const auto revision = dns_revision_;
    auto pending = resolver.resolve(host, port, timeout, dns_stop_.token());
    dns_resolve_result result;
    if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
        result = std::move(*immediate);
    } else {
        result = co_await std::move(std::get<task<dns_resolve_result>>(pending));
    }
    if (primary && revision != dns_revision_) {
        validate_addresses(dns_addresses_);
        co_return dns_addresses_;
    }
    if (!result.error_) {
        if (primary) {
            install_addresses(result);
        } else {
            validate_addresses(result);
        }
    }
    co_return result;
}

task<tl::expected<void, http_client_failure>> http_client_pool::refresh_dns(std::shared_ptr<http_client_pool> self, operation_options options, stop_token host_stop) {
    self->require_fixed_dial();
    try {
        self->require_accepting();
        if (self->closing_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client pool is closed", std::nullopt, nullptr, false);
        }
        ++self->dns_active_;
        struct refresh_lease final {
            http_client_pool& pool_;
            ~refresh_lease() {
                --pool_.dns_active_;
                pool_.dns_changed_.notify();
            }
        } lease{*self};
        dns_resolver resolver(self->worker_);
        const linked_operation_options linked(options, host_stop, self->dns_stop_.token());
        const stop_token& cancellation = linked.options().stop_token_;
        const operation_deadline timeout(options.timeout_.has_value() ? options.timeout_ : std::optional{self->config_.connect_timeout_});
        const auto revision = self->dns_revision_;
        auto pending = resolver.resolve(self->config_.dial_host_, port_number(self->config_.dial_port_), timeout, {.mode_ = dns_resolve_mode::refresh}, cancellation);
        dns_resolve_result result;
        if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
            result = std::move(*immediate);
        } else {
            result = co_await std::move(std::get<task<dns_resolve_result>>(pending));
        }
        if (cancellation.stop_requested()) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP DNS refresh cancelled", std::nullopt, nullptr, false);
        }
        if (timeout.expired()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP DNS refresh timed out", std::nullopt, nullptr, false);
        }
        if (revision == self->dns_revision_) {
            self->install_addresses(std::move(result));
        }
        co_return tl::expected<void, http_client_failure>{};
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

void http_client_pool::schedule_dns_refresh() {
    if (!config_.dns_refresh_interval_ || closing_ || background_joined_) {
        return;
    }
    (void)dns_refresh_timer_.schedule(worker_, deadline_after(config_.dns_refresh_interval_->value()), [this](worker_timer_status outcome) noexcept {
        if (outcome != worker_timer_status::expired || closing_) {
            return;
        }
        try {
            background_tasks_.spawn(background_refresh_dns());
        } catch (...) {
            report_unhandled_failure("HTTP DNS refresh", std::current_exception());
        }
    });
}

namespace {
[[nodiscard]] bool resolved_to(const dns_resolve_result& result, const asio::ip::tcp::endpoint& endpoint) noexcept {
    if (result.literal_) {
        return *result.literal_ == endpoint;
    }
    return std::ranges::any_of(result.addresses_, [&endpoint](const auto& entry) {
        return entry.endpoint() == endpoint;
    });
}
}  // namespace

void http_client_pool::retire_unresolved(std::string_view host, std::uint16_t port, const dns_resolve_result& result) noexcept {
    for_each_connection([host, port, &result](auto& connection) noexcept {
        if (connection_dial_port(connection) != port || !http_ascii_equals_ignore_case(connection_dial_host(connection), host)) {
            return;
        }
        if (const auto peer = connection_peer_endpoint(connection); peer && !resolved_to(result, *peer)) {
            connection.retire_addresses();
        }
    });
}

task<void> http_client_pool::background_refresh_dns() {
    try {
        std::vector<std::pair<std::string, std::uint16_t>> targets;
        for_each_connection([&targets](const auto& connection) {
            if (!connection_is_live(connection)) {
                return;
            }
            const auto host = connection_dial_host(connection);
            if (!client_host_needs_lookup(host)) {
                return;
            }
            const auto port = connection_dial_port(connection);
            for (const auto& target : targets) {
                if (target.second == port && http_ascii_equals_ignore_case(target.first, host)) {
                    return;
                }
            }
            targets.emplace_back(std::string(host), port);
        });
        for (const auto& [host, port] : targets) {
            if (closing_ || !worker_limits_->try_begin_dns_refresh()) {
                break;
            }
            struct refresh_slot final {
                http_client_worker_limits& limits_;
                ~refresh_slot() {
                    limits_.end_dns_refresh();
                }
            } slot{*worker_limits_};
            ++dns_refreshes_;
            dns_resolver resolver(worker_);
            const operation_deadline timeout(config_.connect_timeout_);
            const auto revision = dns_revision_;
            auto pending = resolver.resolve(host, port, timeout, {.mode_ = dns_resolve_mode::refresh}, dns_stop_.token());
            dns_resolve_result result;
            if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
                result = std::move(*immediate);
            } else {
                result = co_await std::move(std::get<task<dns_resolve_result>>(pending));
            }
            if (closing_ || result.error_ || (!result.literal_ && result.addresses_.empty())) {
                continue;
            }
            if (is_primary_dial(config_, host, port)) {
                if (revision == dns_revision_) {
                    try {
                        install_addresses(std::move(result), dns_update_policy::retire_missing);
                    } catch (const http_client_error&) {
                    }
                }
            } else {
                retire_unresolved(host, port, result);
            }
        }
    } catch (...) {
        if (!closing_) {
            report_unhandled_failure("HTTP DNS refresh", std::current_exception());
        }
    }
    schedule_dns_refresh();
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
    pushes_.clear();
    advertisements_.retire();
    response_memory_.reset();
    unlink_all_idle();
    {
        auto retired_connections = std::exchange(connections_, {});
#ifdef RUVIA_ENABLE_HTTP3
        auto retired_http3 = std::exchange(http3_connections_, {});
        decltype(alternative_services_) retired_alternatives;
        retired_alternatives.swap(alternative_services_);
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
            const bool try_http3 = versions.http3_ && ((!versions.http1_ && !versions.http2_) || (!request.is_upgrade() && !alternative_services_.empty()));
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

template <typename callback_type>
void http_client_pool::for_each_connection(callback_type&& callback) const {
    for (const auto& owner : connections_.owners_) {
        if (owner) {
            callback(*owner);
        }
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (const auto& owner : http3_connections_.owners_) {
        if (owner) {
            callback(*owner);
        }
    }
#endif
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
        while (auto* node = list.oldest()) {
            unlink_idle(*node);
        }
    }
}

void http_client_pool::enforce_idle_limits() noexcept {
    const auto& limits = config_.connection_limits_;
    while (idle_lists_[0].size() > limits.max_idle_http1_) {
        evict_idle_node(*idle_lists_[0].oldest());
    }
    while (idle_lists_[1].size() > limits.max_idle_multiplexed_) {
        evict_idle_node(*idle_lists_[1].oldest());
    }
    worker_limits_->enforce_idle_limits();
}

bool http_client_pool::close_least_recent_idle(std::optional<http_client_idle_kind> kind) noexcept {
    if (kind.has_value()) {
        auto* const victim = idle_lists_[static_cast<std::size_t>(*kind)].oldest();
        if (victim == nullptr) {
            return false;
        }
        evict_idle_node(*victim);
        return true;
    }
    auto* const oldest_http1 = idle_lists_[0].oldest();
    auto* const oldest_mux = idle_lists_[1].oldest();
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
    struct connection_use final {
        http_client_pool& pool_;
        http_client_connection& connection_;
        bool fresh_;
        ~connection_use() {
            if (fresh_) {
                connection_.close();
            }
            pool_.release_connection(connection_);
        }
    } use{*this, *connection_value, request.options_.fresh_connection_};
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
    struct http1_release final {
        pool_lease_scheduler& scheduler_;
        std::size_t slot_;
        ~http1_release() {
            scheduler_.release(slot_);
        }
    } release{connection_value.http1_scheduler_, slot};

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
    const auto names_route = [&route](const alternative_service& service) noexcept {
        return service.route_port_ == route.dial_port_ && http_ascii_equals_ignore_case(service.route_host_, route.dial_host_) && http_ascii_equals_ignore_case(service.server_name_, route.server_name_);
    };
    std::vector<alternative_service> previous;
    std::size_t unrelated = 0;
    bool first = true;
    std::optional<std::uint64_t> response_age;
    std::chrono::steady_clock::time_point observed_at;
    for (const auto& field : fields) {
        if (!http_ascii_equals_ignore_case(field.name(), "alt-svc")) {
            continue;
        }
        if (first) {
            previous.reserve(static_cast<std::size_t>(std::ranges::count_if(alternative_services_, names_route)));
            auto retained = alternative_services_.begin();
            for (auto position = alternative_services_.begin(); position != alternative_services_.end(); ++position) {
                if (names_route(*position)) {
                    previous.push_back(std::move(*position));
                } else {
                    if (retained != position) {
                        *retained = std::move(*position);
                    }
                    ++retained;
                }
            }
            alternative_services_.erase(retained, alternative_services_.end());
            unrelated = alternative_services_.size();
            first = false;
        }
        auto value = http_trim_ows(field.value());
        if (value == "clear") {
            std::erase_if(alternative_services_, names_route);
            return;
        }
        http_visit_comma_separated_quoted_field_items(value, [&](std::string_view member) {
            if (unrelated == 0 && alternative_services_.size() == config_.http3_.max_alt_svc_entries_) {
                return false;
            }
            if (member.empty()) {
                return true;
            }
            const auto first_semi = http_find_unquoted_delimiter(member, 0, ';');
            auto authority = http_trim_ows(member.substr(0, first_semi));
            auto params_tail = first_semi < member.size() ? member.substr(first_semi + 1) : std::string_view{};
            const auto equals = authority.find('=');
            if (equals == std::string_view::npos || http_trim_ows(authority.substr(0, equals)) != "h3") {
                return true;
            }
            std::string decoded;
            authority = alt_svc_authority_text(http_trim_ows(authority.substr(equals + 1)), decoded);
            if (authority.empty()) {
                return true;
            }
            std::string_view advertised_host;
            std::uint16_t port = 0;
            if (authority.front() == ':') {
                const auto port_text = authority.substr(1);
                unsigned parsed_port = 0;
                const auto parsed = std::from_chars(port_text.data(), port_text.data() + port_text.size(), parsed_port);
                if (parsed.ec != std::errc{} || parsed.ptr != port_text.data() + port_text.size() || parsed_port == 0 || parsed_port > 65535) {
                    return true;
                }
                port = static_cast<std::uint16_t>(parsed_port);
            } else {
                const auto parsed_authority = parse_http_authority(authority);
                if (!parsed_authority || parsed_authority->port_kind() != http_authority_port_kind::value || parsed_authority->port()->value() == 0) {
                    return true;
                }
                port = parsed_authority->port()->value();
                advertised_host = parsed_authority->host();
            }
            const auto dial_host = alt_svc_dial_host(advertised_host, route.dial_host_);
            if (dial_host.size() > 253) {
                return true;
            }
            std::uint64_t age = 86400;
            bool valid = true;
            bool age_seen = false;
            std::size_t param_start = 0;
            while (param_start < params_tail.size()) {
                const auto param_end = param_start + http_find_unquoted_delimiter(params_tail.substr(param_start), 0, ';');
                const auto parameter = http_trim_ows(params_tail.substr(param_start, param_end - param_start));
                param_start = param_end + 1;
                const auto separator = parameter.find('=');
                if (separator == std::string_view::npos) {
                    continue;
                }
                if (!http_ascii_equals_ignore_case(http_trim_ows(parameter.substr(0, separator)), "ma")) {
                    continue;
                }
                if (age_seen) {
                    valid = false;
                    break;
                }
                age_seen = true;
                const auto seconds = parse_alt_svc_max_age(http_trim_ows(parameter.substr(separator + 1)));
                if (!seconds) {
                    valid = false;
                    break;
                }
                age = *seconds;
            }
            if (!valid || age == 0) {
                return true;
            }
            if (!response_age) {
                observed_at = std::chrono::steady_clock::now();
                response_age = 0;
                if (request_time) {
                    const auto received = std::time(nullptr);
                    response_age = compute_http_cache_age(fields, *request_time, received, received);
                }
            }
            if (age <= *response_age) {
                return true;
            }
            const auto expires = deadline_after(observed_at, std::chrono::duration<std::uint64_t, std::chrono::seconds::period>(age - *response_age));
            if (alternative_services_.size() == config_.http3_.max_alt_svc_entries_) {
                const auto unrelated_end = alternative_services_.begin() + static_cast<std::ptrdiff_t>(unrelated);
                alternative_services_.erase(std::ranges::min_element(alternative_services_.begin(), unrelated_end, {}, &alternative_service::used_));
                --unrelated;
            }
            alternative_service entry{
                .route_host_ = std::string(route.dial_host_),
                .route_port_ = route.dial_port_,
                .server_name_ = std::string(route.server_name_),
                .host_ = std::string(advertised_host),
                .port_ = port,
                .expires_ = expires,
                .used_ = ++alternative_clock_,
            };
            for (const auto& failed : previous) {
                if (failed.port_ == port && http_ascii_equals_ignore_case(alt_svc_dial_host(failed.host_, route.dial_host_), dial_host)) {
                    entry.broken_until_ = failed.broken_until_;
                }
            }
            alternative_services_.push_back(std::move(entry));
            return true;
        });
    }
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
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(alternative_services_, [now](const alternative_service& service) {
            return service.expires_ <= now;
        });
        auto* const alternative = find_alternative_service(route, now);
        if (alternative == nullptr) {
            co_return false;
        }
        alternative->used_ = ++alternative_clock_;
        alternative_host.assign(alternative->host_);
        host = alt_svc_dial_host(alternative_host, route.dial_host_);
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
    struct connection_use final {
        http_client_pool& pool_;
        http3_client_connection& connection_;
        bool fresh_;
        ~connection_use() {
            if (fresh_) {
                connection_.close();
            }
            pool_.release_connection(connection_);
        }
    } use{*this, *selected, fresh};
    const auto used = co_await selected->execute(request, !required, alt_used, deadlines, acquire_timeout, stop, state);
    if (!used) {
        for (auto& service : alternative_services_) {
            if (service.port_ == port && http_ascii_equals_ignore_case(alt_svc_dial_host(service.host_, route.dial_host_), host) && service.route_port_ == route.dial_port_ && http_ascii_equals_ignore_case(service.route_host_, route.dial_host_) && http_ascii_equals_ignore_case(service.server_name_, route.server_name_)) {
                service.broken_until_ = deadline_after(alternative_service_retry_delay);
            }
        }
    }
    co_return used;
}

http_client_pool::alternative_service* http_client_pool::find_alternative_service(const http_client_route& route, std::chrono::steady_clock::time_point now) noexcept {
    for (auto& service : alternative_services_) {
        if (service.broken_until_ <= now && service.route_port_ == route.dial_port_ && http_ascii_equals_ignore_case(service.route_host_, route.dial_host_) && http_ascii_equals_ignore_case(service.server_name_, route.server_name_)) {
            return &service;
        }
    }
    return nullptr;
}

task<std::optional<http_tunnel_input>> http_client_pool::read_http3_tunnel_input(http_client_response_state& state, operation_options operation) {
    auto lane = acquire_operation_lane(state.body_operation_active_, "HTTP/3 tunnel input is already active");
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
            release_response_data(state);
            co_return result;
        }
        if (auto* const tunnel = state.tunnel(); tunnel != nullptr && tunnel->http3_datagrams_ && !tunnel->http3_datagrams_->queue_.empty()) {
            auto& datagrams = *tunnel->http3_datagrams_;
            http_tunnel_input result{std::move(datagrams.queue_.front()), true};
            datagrams.bytes_ -= result.bytes_.size();
            datagrams.reservation_.shrink_to(datagrams.bytes_);
            datagrams.queue_.pop_front();
            co_return result;
        }
        state.rethrow_response_failure();
        if (state.pool_closed_ || state.abandoned_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel input closed");
        }
        if (state.receive_complete()) {
            co_return std::nullopt;
        }
        state.throw_if_read_interrupted();
        co_await state.body_signal_.wait();
    }
}

task<bool> http_client_pool::send_http3_datagram(http_client_response_state& state, std::string_view payload, operation_options operation) {
    auto* const tunnel = state.tunnel();
    auto* const connection_value = tunnel && state.transport_ == http_client_response_transport::http3 ? find_http3_connection(state) : nullptr;
    if (connection_value == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel output closed");
    }
    auto lane = acquire_operation_lane(tunnel->output_.operation_active_, "HTTP/3 tunnel output is already active");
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
        auto* const oldest = list.oldest();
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

namespace ruvia {
http_client_push::http_client_push(http_client_response response) noexcept :
    response_(std::move(response)) {}
http_client_push::http_client_push(http_client_push&& other) noexcept :
    response_(std::move(other.response_)) {}
http_client_push& http_client_push::operator=(http_client_push&& other) noexcept {
    if (this != &other) {
        release();
        response_ = std::move(other.response_);
    }
    return *this;
}
http_client_push::~http_client_push() {
    release();
}
void http_client_push::release() noexcept {
    if (auto* state_value = response_.state_; state_value != nullptr) {
        if (!state_value->memory_domain().worker().is_current()) {
            std::terminate();
        }
        if (auto* push_mode = state_value->push()) {
            push_mode->response_.release(response_);
        }
    }
    response_.release();
}
const http2_push_request& http_client_push::request() const& {
    const auto* state_value = response_.state_;
    const auto* push_mode = state_value != nullptr ? state_value->push() : nullptr;
    if (push_mode == nullptr) {
        throw std::logic_error("push owner has moved");
    }
    if (!state_value->memory_domain().worker().is_current()) {
        throw std::logic_error("push requires its owner worker");
    }
    return push_mode->promised_request_;
}
task<tl::expected<http_client_response, http_client_failure>> http_client_push::response(operation_options operation) & {
    auto* state_value = response_.state_;
    (void)request();
    auto& push_mode = *state_value->push();
    if (push_mode.response_.taken() || push_mode.response_.has_pending_receive()) {
        throw std::logic_error("push response has already been transferred or is active");
    }
    return push_mode.response_.receive(http_client_response(state_value), "HTTP push failed before its response head", std::move(operation));
}
}  // namespace ruvia
