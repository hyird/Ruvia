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

#include "http1_client_exchange.h"
#include "http3_client_connection.h"
#include "http_client_config_storage.h"
#include "http_client_connection.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "ruvia/asio_ip_endpoint.h"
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

// Position for a new connection owner: the first free entry, else appended.
// Existing owners never move; only the vector of owner pointers may grow.
template <typename owner_type>
[[nodiscard]] std::size_t free_connection_position(std::vector<owner_type>& owners) {
    const auto free = std::ranges::find(owners, nullptr, &owner_type::get);
    if (free != owners.end()) {
        return static_cast<std::size_t>(free - owners.begin());
    }
    owners.emplace_back(nullptr, typename owner_type::deleter_type{});
    return owners.size() - 1;
}

template <typename owner_type>
[[nodiscard]] auto* find_connection_slot(std::vector<owner_type>& owners, const http_client_response_state& state_value) noexcept {
    if (state_value.connection_index_ >= owners.size()) {
        return static_cast<typename owner_type::element_type*>(nullptr);
    }
    auto* const connection_value = owners[state_value.connection_index_].get();
    return connection_value != nullptr && connection_value->serial() == state_value.connection_serial_ ? connection_value : nullptr;
}

[[nodiscard]] bool is_primary_dial(const http_client_config_storage& config, std::string_view host, std::uint16_t port) noexcept {
    return port == config.dial_port_ && http_ascii_equals_ignore_case(host, config.dial_host_);
}

[[nodiscard]] bool is_multiplexed_connection(const http_client_connection& connection) noexcept {
    return connection.protocol_ != http_client_connection::protocol_type::http1;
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

void close_idle_connection(http_client_connection& connection) noexcept {
    connection.close_idle();
}

#ifdef RUVIA_ENABLE_HTTP3
[[nodiscard]] constexpr bool is_multiplexed_connection(const http3_client_connection&) noexcept {
    return true;
}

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

void close_idle_connection(http3_client_connection& connection) noexcept {
    connection.close();
}

// How long an alternative service that failed to connect stays unused.
constexpr std::chrono::minutes alternative_service_retry_delay{5};

// Borrow the usual unescaped authority. Only a quoted-pair needs decoded storage.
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
    // A URI IP literal retains brackets in Alt-Used, not when dialing.
    return advertised_host.starts_with('[') ? advertised_host.substr(1, advertised_host.size() - 2) : advertised_host;
}
#endif
}  // namespace

bool can_retry_reused_connection_request(std::optional<std::error_code> failure, const http_client_request_storage& request, const http_client_response_state& response) noexcept {
    return failure == make_error_code(http_client_errc::io_error) && request.upload() == nullptr && !request.is_tunnel() && is_http_method_idempotent(request.method()) && !response.head_ready_ && response.informational_.empty() && !response.abandoned_;
}

// Moves a request from buffered to in flight once a connection serves it.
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

// One admission wait's cancellation: a stop reaches cancel_operation_by_id(),
// which wakes admission waiters to observe it.
struct http_client_pool::admission_waiter final {
    admission_waiter(http_client_pool& pool, http_client_response_state& state_value, const stop_token& stop) :
        pool_(pool),
        next_(pool.admission_waiters_),
        cancellation_(pool.cancellation_target_, cancellation_id_, state_value) {
        pool_.admission_waiters_ = this;
        try {
            cancellation_.arm(stop);
        } catch (...) {
            unlink();
            throw;
        }
    }
    admission_waiter(const admission_waiter&) = delete;
    admission_waiter& operator=(const admission_waiter&) = delete;
    ~admission_waiter() {
        unlink();
    }
    void unlink() noexcept {
        auto** link = &pool_.admission_waiters_;
        while (*link != this) {
            if (*link == nullptr) {
                std::terminate();
            }
            link = &(*link)->next_;
        }
        *link = next_;
    }

    http_client_pool& pool_;
    admission_waiter* next_;
    std::uint64_t cancellation_id_{};
    http_client_response_cancellation<http_client_cancellation_target> cancellation_;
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
    // Connections are created on demand; a DNS alias still needs its lookup
    // pool from the start.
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
            // Only connections dialed through this snapshot: request routes
            // with their own dial host keep theirs.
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
        // Distinct DNS dial targets of the live connections; IP literals and
        // routes without a connection cost no query.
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
            // A worker running its bound of refreshes defers the rest to the next period.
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
                        // A snapshot the validator rejects leaves the previous one.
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
    // Cold construction publishes no response or worker-local connection
    // work. A joined pool has already retired both. Only an active pool
    // needs the worker-affine shutdown path.
    if (response_memory_ && response_memory_->active()) {
        close_now();
        worker_limits_->leave(*this);
    }
    cancellation_target_->detach(*this);
}

void http_client_pool::close_now() noexcept {
    if (std::exchange(closing_, true)) {
        return;
    }
    dns_refresh_timer_.cancel();
    dns_stop_.request_stop();
    // Admission waiters observe closing_; connection shutdown aborts every
    // connect and exchange.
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
    worker_limits_->leave(*this);
    std::exception_ptr failure;
    try {
        co_await background_tasks_.join();
    } catch (...) {
        // A child failure is observable only after join retired every child.
        // If join itself could not start, its live drivers still borrow the
        // transport owners below: this is a terminal ownership violation.
        if (background_tasks_.size() != 0) {
            std::terminate();
        }
        failure = std::current_exception();
    }
    while (dns_active_ != 0) {
        co_await dns_changed_.wait();
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (auto& connection_value : http3_connections_) {
        if (connection_value) {
            co_await connection_value->join();
        }
    }
#endif
    // Consumers own their response storage independently of transport. Retire
    // every client borrow, including completed responses, before its owners.
    response_memory_->detach_transport_bindings(*this);
    pushes_.clear();
    advertisements_.retire();
    response_memory_.reset();
    {
        decltype(connections_) retired_connections;
        retired_connections.swap(connections_);
#ifdef RUVIA_ENABLE_HTTP3
        decltype(http3_connections_) retired_http3;
        retired_http3.swap(http3_connections_);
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
    std::size_t idle = 0;
    for_each_connection([&idle](const auto& connection_value) noexcept {
        idle += connection_value.idle() ? 1U : 0U;
    });
    return {.buffered_requests_ = requests_buffered_, .in_flight_requests_ = requests_in_flight_, .completed_requests_ = completed_requests_, .failed_requests_ = failed_requests_, .plaintext_bytes_sent_ = wire_counters_.sent_, .plaintext_bytes_received_ = wire_counters_.received_, .idle_connections_with_pending_input_ = idle_connections_with_pending_input_, .open_connections_ = open_connections_, .idle_connections_ = idle, .dns_refreshes_ = dns_refreshes_, .dropped_advertisements_ = advertisements_.dropped(), .received_pushes_ = received_pushes_, .rejected_pushes_ = rejected_pushes_};
}

void http_client_pool::cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
    if (cancellation_id == 0) {
        return;
    }
    for (auto* waiter = admission_waiters_; waiter != nullptr; waiter = waiter->next_) {
        if (waiter->cancellation_id_ == cancellation_id) {
            admission_signal_.notify();
            return;
        }
    }
    (void)any_connection([cancellation_id](auto& connection_value) noexcept {
        return connection_value.cancel_by_id(cancellation_id);
    });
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
    state_value.max_decompression_ratio_ = config_.max_decompression_ratio_;
    state_value.max_decompressed_response_bytes_ = config_.max_decompressed_response_bytes_;
    state_value.effective_connect_timeout_ = detail::constrain_http_client_timeout(config_.connect_timeout_, request.options_.timeouts_.connect_);
    state_value.effective_read_timeout_ = detail::constrain_http_client_timeout(config_.read_timeout_, request.options_.timeouts_.read_);
    state_value.effective_write_timeout_ = detail::constrain_http_client_timeout(config_.write_timeout_, request.options_.timeouts_.write_);
    state_value.effective_acquire_timeout_ = detail::constrain_http_client_timeout(config_.acquire_timeout_, request.options_.timeouts_.acquire_);
    state_value.decode_content_ = request.options_.decode_content_.value_or(config_.decode_content_);
    state_value.informational_callback_ = request.informational_;
    if (state_value.tunnel_) {
        request.bind_tunnel(*state_value.tunnel_);
    }
    if (state_value.upload_) {
        request.bind_upload(*state_value.upload_);
    }
    background_tasks_.spawn(execute_into(std::move(request), std::move(options), &state_value));
}

task<tl::expected<http_client_tunnel_result, http_client_failure>> http_client_pool::open_tunnel(http_client_request_storage request, http_client_tunnel_config config, operation_options options) {
    try {
        require_accepting();
        http_client_response response(*this);
        auto& state_value = *response.state_;
        state_value.tunnel_.emplace(state_value, config, request.udp_tunnel());
        spawn_request(std::move(request), std::move(options), state_value);
        co_await state_value.await_head("CONNECT handshake failed");
        if (state_value.tunnel_->accepted_) {
#ifdef RUVIA_ENABLE_HTTP3
            if (state_value.transport_ == http_client_response_transport::http3) {
                state_value.tunnel_->bind_native_datagrams();
            }
#endif
            co_return http_client_tunnel_result(http_client_tunnel(std::move(response)));
        }
        co_return http_client_tunnel_result(std::move(response));
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

http_client_exchange http_client_pool::open_request(http_client_request_storage request, http_client_upload_config upload, operation_options options) {
    require_accepting();
    http_client_response response(*this);
    auto& state_value = *response.state_;
    state_value.upload_.emplace(state_value.memory_domain().worker(), upload);
    state_value.upload_->content_released_ = upload.expectation_ == http_client_request_expectation::none;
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

task<void> http_client_pool::execute_into(http_client_request_storage request, operation_options options, http_client_response_state* state_value) {
    http_client_response keep_alive(state_value);
    try {
        try {
            throw_if_abandoned(*state_value);
            // A CONNECT method names a tunnel on every HTTP version, so reject
            // a regular request before choosing a route or writing any bytes.
            if (!request.is_tunnel() && http_request_head_view{.method_ = request.method()}.kind() != http_request_head_kind::regular) {
                throw http_client_error(make_error_code(http_client_errc::invalid_request), "CONNECT requires the tunnel request entry");
            }
            // The storage is at its final address in this frame.
            request.resolve_route(config_);
        } catch (...) {
            ++failed_requests_;
            throw;
        }
        // Response heads borrow this route only while the exchange runs.
        struct route_binding final {
            http_client_response_state& state_;
            ~route_binding() {
                state_.route_ = nullptr;
            }
        } route_binding_value{*state_value};
        state_value->route_ = &request.route();
        const auto timeout = operation_deadline(options.timeout_).constrained_by(config_.request_timeout_);
        if (state_value->upload_) {
            state_value->upload_->redirect_deadline_ = timeout;
        }
        std::optional<linked_operation_options> linked_without_dns;
        std::optional<linked_operation_options> linked_with_dns;
        if (request.informational_) {
            linked_with_dns.emplace(options, request.host_stop(), dns_stop_.token());
        } else {
            linked_without_dns.emplace(options, request.host_stop());
        }
        const stop_token& cancellation = linked_with_dns ? linked_with_dns->options().stop_token_ : linked_without_dns->options().stop_token_;
        state_value->informational_stop_ = cancellation;
        const auto acquire_timeout = timeout.constrained_by(state_value->effective_acquire_timeout_);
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
            if (!try_http3 || !co_await execute_http3(request, timeout, acquire_timeout, cancellation, *state_value, admission)) {
#endif
                co_await execute_tcp_request(request, timeout, acquire_timeout, cancellation, *state_value, admission);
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
            // Other exception types are already captured unchanged.
        }
        if (state_value->complete_ && state_value->upload_ && !state_value->failure_) {
            if (!state_value->upload_->failure_) {
                state_value->upload_->failure_ = failure;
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
    state_value->head_signal_.notify();
    state_value->body_signal_.notify();
}

void http_client_pool::require_accepting() const {
    // join() retires background_tasks_, which then rejects every spawn.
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
void http_client_pool::for_each_connection(callback_type&& callback) {
    for (auto& owner : connections_) {
        if (owner) {
            callback(*owner);
        }
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (auto& owner : http3_connections_) {
        if (owner) {
            callback(*owner);
        }
    }
#endif
}

template <typename callback_type>
void http_client_pool::for_each_connection(callback_type&& callback) const {
    for (const auto& owner : connections_) {
        if (owner) {
            callback(*owner);
        }
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (const auto& owner : http3_connections_) {
        if (owner) {
            callback(*owner);
        }
    }
#endif
}

template <typename predicate_type>
bool http_client_pool::any_connection(predicate_type&& predicate) noexcept {
    for (auto& owner : connections_) {
        if (owner && predicate(*owner)) {
            return true;
        }
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (auto& owner : http3_connections_) {
        if (owner && predicate(*owner)) {
            return true;
        }
    }
#endif
    return false;
}

template <typename predicate_type>
bool http_client_pool::any_connection(predicate_type&& predicate) const noexcept {
    for (const auto& owner : connections_) {
        if (owner && predicate(*owner)) {
            return true;
        }
    }
#ifdef RUVIA_ENABLE_HTTP3
    for (const auto& owner : http3_connections_) {
        if (owner && predicate(*owner)) {
            return true;
        }
    }
#endif
    return false;
}

template <typename owner_type>
bool http_client_pool::reclaim_connection_slots(std::vector<owner_type>& owners) noexcept {
    bool reclaimed = false;
    constexpr bool is_http3 = !std::is_same_v<typename owner_type::element_type, http_client_connection>;
    for (std::size_t index = 0; index < owners.size(); ++index) {
        auto& owner = owners[index];
        if (owner && owner->reclaimable()) {
            unregister_origin_slot(owner->origin_key(), is_http3, index);
            owner.reset();
            --open_connections_;
            reclaimed = true;
        }
    }
    while (!owners.empty() && !owners.back()) {
        owners.pop_back();
    }
    return reclaimed;
}

template <typename owner_type, typename factory_type>
auto* http_client_pool::emplace_connection_slot(std::vector<owner_type>& owners, bool fresh, factory_type&& factory) {
    start_reclaimer();
    const auto index = free_connection_position(owners);
    auto owner = factory(index, ++next_connection_serial_);
    constexpr bool is_http3 = !std::is_same_v<typename owner_type::element_type, http_client_connection>;
    register_origin_slot(owner->origin_key(), is_http3, index);
    // Once indexed, installing the owner and charging its quota cannot throw.
    owner->fresh_ = fresh;
    owners[index] = std::move(owner);
    ++open_connections_;
    return owners[index].get();
}

template <typename connection_type>
void http_client_pool::claim_connection(connection_type& connection_value, request_admission& admission) noexcept {
    if (connection_value.idle_order_ != 0) {
        auto& counter = is_multiplexed_connection(connection_value) ? idle_multiplexed_ : idle_http1_;
        counter -= counter != 0 ? 1U : 0U;
        connection_value.idle_order_ = 0;
    }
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
    if (connection_value.users_ == 0 && connection_value.idle()) {
        mark_idle(connection_value.idle_order_, is_multiplexed_connection(connection_value));
    }
    if (connection_value.reclaimable()) {
        connection_retired();
    } else {
        admission_changed();
    }
}

http_client_connection* http_client_pool::find_connection(const http_client_response_state& state_value) noexcept {
    return find_connection_slot(connections_, state_value);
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
        worker_limits_->join(*this);
        // Construction can happen outside the bound worker. Only a pool
        // starting its first connection needs a worker-local refresh timer.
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
    // Runs on its own worker turn, after the coroutine that retired a
    // connection unwound: reclaimable() owners have no borrower left.
    bool reclaimed = reclaim_connection_slots(connections_);
#ifdef RUVIA_ENABLE_HTTP3
    reclaimed = reclaim_connection_slots(http3_connections_) || reclaimed;
#endif
    if (reclaimed) {
        admission_signal_.notify();
    }
}

void http_client_pool::register_origin_slot(const http_origin_pool_key& key, bool http3, std::size_t index) {
    auto [it, inserted] = origin_buckets_.try_emplace(key, http3, index);
    if (!inserted) {
        it->second.slots(http3).push_back(index);
    }
}

void http_client_pool::unregister_origin_slot(const http_origin_pool_key& key, bool http3, std::size_t index) noexcept {
    const auto it = origin_buckets_.find(key);
    if (it == origin_buckets_.end()) {
        return;
    }
    std::erase(it->second.slots(http3), index);
    if (it->second.tcp_slots_.empty() && it->second.http3_slots_.empty()) {
        origin_buckets_.erase(it);
    }
}

void http_client_pool::mark_idle(std::uint64_t& idle_order, bool multiplexed) noexcept {
    if (idle_order == 0) {
        ++(multiplexed ? idle_multiplexed_ : idle_http1_);
    }
    idle_order = worker_limits_->next_idle_order();
    enforce_idle_limits();
}

std::optional<http_client_pool::idle_slot> http_client_pool::oldest_idle_slot(std::optional<bool> multiplexed) const noexcept {
    // Only eviction needs the minimum. Reusing a connection updates its own
    // timestamp without allocating or retaining a history of pool activity.
    std::optional<idle_slot> oldest;
    for_each_connection([&](const auto& owner) noexcept {
        if (owner.idle_order_ == 0 || owner.users_ != 0 || !owner.idle() || (multiplexed && *multiplexed != is_multiplexed_connection(owner))) {
            return;
        }
        if (!oldest || owner.idle_order_ < oldest->order_) {
            constexpr bool http3 = !std::is_same_v<std::decay_t<decltype(owner)>, http_client_connection>;
            oldest = idle_slot{.index_ = owner.index(), .order_ = owner.idle_order_, .http3_ = http3};
        }
    });
    return oldest;
}

std::size_t http_client_pool::idle_count(bool multiplexed) const noexcept {
    return multiplexed ? idle_multiplexed_ : idle_http1_;
}

std::optional<std::uint64_t> http_client_pool::least_recent_idle(bool multiplexed) const noexcept {
    if (const auto slot = oldest_idle_slot(multiplexed)) {
        return slot->order_;
    }
    return std::nullopt;
}

void http_client_pool::enforce_idle_limits() noexcept {
    const auto& limits = config_.connection_limits_;
    if (idle_http1_ > limits.max_idle_http1_ || idle_multiplexed_ > limits.max_idle_multiplexed_) {
        recount_idle();
        while (idle_http1_ > limits.max_idle_http1_ && close_least_recent_idle(false)) {
        }
        while (idle_multiplexed_ > limits.max_idle_multiplexed_ && close_least_recent_idle(true)) {
        }
    }
    worker_limits_->enforce_idle_limits();
}

void http_client_pool::recount_idle() noexcept {
    // The counters are upper bounds: a connection also stops idling by
    // closing on its own.
    idle_http1_ = 0;
    idle_multiplexed_ = 0;
    for_each_connection([this](auto& owner) noexcept {
        if (owner.idle_order_ == 0) {
            return;
        }
        if (!owner.idle()) {
            owner.idle_order_ = 0;
            return;
        }
        ++(is_multiplexed_connection(owner) ? idle_multiplexed_ : idle_http1_);
    });
}

bool http_client_pool::close_least_recent_idle(std::optional<bool> multiplexed) noexcept {
    const auto slot = oldest_idle_slot(multiplexed);
    if (!slot) {
        return false;
    }
    const auto evict = [this](auto& owner) noexcept {
        auto& count = is_multiplexed_connection(owner) ? idle_multiplexed_ : idle_http1_;
        --count;
        owner.idle_order_ = 0;
        close_idle_connection(owner);
    };
#ifdef RUVIA_ENABLE_HTTP3
    if (slot->http3_) {
        evict(*http3_connections_[slot->index_]);
        return true;
    }
#endif
    evict(*connections_[slot->index_]);
    return true;
}

bool http_client_pool::admits_new_connection() noexcept {
    const auto& max_open = config_.connection_limits_.max_open_;
    if (!max_open || open_connections_ < *max_open) {
        return true;
    }
    // An owner nothing uses that no longer idles is closing; its reclamation
    // frees a position, so no further idle connection is closed for it.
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
    // A connection available at once is taken even past the bound; only
    // waiting is bounded.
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
    // HTTP/1.1 Upgrade never runs over h2 (RFC 9113 section 8.6).
    if (request.is_upgrade() || !versions.http2_) {
        return client_alpn::http11;
    }
    if (!versions.http1_) {
        return client_alpn::http2;
    }
    // Plaintext offers nothing to negotiate: HTTP/1.1 is preferred to h2c.
    return config_.scheme_ == http_scheme::http || prefers_http11_ ? client_alpn::http11 : client_alpn::negotiate;
}

task<http_client_connection*> http_client_pool::acquire_tcp_connection(const http_client_request_storage& request, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state_value, request_admission& admission) {
    const auto& route = request.route();
    const auto offer = tcp_offer(request);
    const bool fresh = request.options_.fresh_connection_;
#ifdef RUVIA_ENABLE_HTTP2
    const bool may_multiplex = offer == client_alpn::http2 || offer == client_alpn::negotiate;
#endif
    admission_waiter waiter(*this, state_value, stop);
    // Every admission wake rescans the owners. Each candidate is classified
    // by its use state first; only one that would change the choice pays the
    // route comparison, so a busy HTTP/1 connection never does.
    const auto serves_route = [&route, offer](const http_client_connection& candidate) noexcept {
        return candidate.serves(route.dial_host_, route.dial_port_, route.server_name_, offer);
    };
    for (;;) {
        throw_if_admission_ended(stop, state_value);
        http_client_connection* selected = nullptr;
        http_client_connection* reconnectable = nullptr;
        bool negotiating = false;
        // A fresh_connection request reuses nothing.
        if (!fresh) {
            const auto bucket_key = make_http_origin_pool_key_view(config_.scheme_, origin_pool_key_host(route.server_name_, route.dial_host_), route.dial_port_, config_.tls_profile_id());
            if (const auto bucket_it = origin_buckets_.find(bucket_key); bucket_it != origin_buckets_.end()) {
                for (const std::size_t slot_index : bucket_it->second.tcp_slots_) {
                    auto* const candidate = connections_[slot_index].get();
                    if (candidate == nullptr) {
                        continue;
                    }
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
                    if (candidate->users_ != 0) {
                        // A connection of this route still negotiating may offer h2.
                        negotiating = negotiating || (may_multiplex && candidate->protocol_ == http_client_connection::protocol_type::unknown && serves_route(*candidate));
                        continue;
                    }
#else
                    if (candidate->users_ != 0) {
                        continue;
                    }
#endif
                    // The most recently used idle HTTP/1 connection, so the others age out.
                    if (candidate->protocol_ == http_client_connection::protocol_type::http1 && candidate->connected_ && candidate->http1_operations_ == 0 && (selected == nullptr || candidate->idle_order_ > selected->idle_order_) && serves_route(*candidate)) {
                        selected = candidate;
                    }
                }
            }
        }
        if (selected == nullptr && !negotiating) {
            selected = reconnectable;
        }
        if (selected == nullptr && !negotiating && admits_new_connection()) {
            selected = emplace_connection_slot(connections_, fresh, [&](std::size_t index, std::uint64_t serial) {
                return std::make_unique<http_client_connection>(*this, index, serial, route.dial_host_, route.dial_port_, route.server_name_, route.alias_transport_, offer);
            });
        }
        if (selected != nullptr) {
            claim_connection(*selected, admission);
            co_return selected;
        }
        co_await wait_for_admission(acquire_timeout);
    }
}

task<void> http_client_pool::execute_tcp_request(const http_client_request_storage& request, const operation_deadline& timeout, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state_value, request_admission& admission) {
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
    state_value.connection_index_ = connection_value->index();
    state_value.connection_serial_ = connection_value->serial();
    auto& connection = *connection_value;
    std::optional<std::uint64_t> connected_http1_generation;
#ifdef RUVIA_ENABLE_HTTP2
    // A cancelled HTTP/1 producer still owns its SSL stream until its
    // serialized exchange unwinds. Join that exchange before reconnecting,
    // including when negotiated HTTP/2-capacity leases share the pool slot.
    if (connection.protocol_ == http_client_connection::protocol_type::http2) {
        // A request-local failure must not discard a shared session. If its
        // replacement speaks HTTP/1.1, continue with that fresh connection.
        if (co_await connection.execute_http2(request, timeout, acquire_timeout, stop, state_value)) {
            co_return;
        }
        connected_http1_generation = connection.generation_;
    }
#endif
    if (co_await execute_http1(connection, request, timeout, acquire_timeout, stop, state_value, connected_http1_generation)) {
        co_return;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (co_await connection.execute_http2(request, timeout, acquire_timeout, stop, state_value)) {
        co_return;
    }
    // The HTTP/2 session negotiated above ended before this request could use
    // it and its replacement speaks HTTP/1.1. One protocol change per request,
    // unless the origin required HTTP/1.1: then the replacement offered no h2
    // and the change is final.
    if (!prefers_http11() || !co_await execute_http1(connection, request, timeout, acquire_timeout, stop, state_value, connection.generation_)) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "upstream renegotiated the protocol repeatedly");
    }
#endif
}

task<bool> http_client_pool::execute_http1(http_client_connection& connection_value, const http_client_request_storage& request, const operation_deadline& timeout, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& state_value, std::optional<std::uint64_t> connected_http1_generation) {
    // A negotiated HTTP/1 connection can have several operations that already
    // hold outer HTTP/2-capacity slots. Waiting for this connection's single
    // exchange slot does not own its socket: a timeout/cancellation here must
    // not close the exchange currently using it.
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
    // A previous HTTP/1 exchange may have closed this connection while this
    // request waited for the serial exchange slot. Reconnect only after
    // acquiring that slot, so the connection cannot be replaced underneath
    // an active HTTP/1 exchange. Every final failure below closes the
    // connection before the slot is released; pool handoff resumes the next
    // waiter synchronously.
    try {
        // The HTTP/2 fallback already connected and negotiated HTTP/1.
        // Do not idle-probe this fresh TLS stream before its first response:
        // session tickets can look like unsolicited response bytes. A connect
        // or exchange while waiting for this slot invalidates the snapshot.
        bool reused_http1 = false;
        if (!connection_value.connected_ || connected_http1_generation != connection_value.generation_) {
            reused_http1 = co_await connection_value.ensure_connected(timeout, acquire_timeout, stop_token_value, state_value);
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
                co_await exchange.run(request, timeout, stop_token_value, state_value);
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
            (void)co_await connection_value.ensure_connected(timeout, acquire_timeout, stop_token_value, state_value);
            if (connection_value.protocol_ == http_client_connection::protocol_type::http2) {
                co_return false;
            }
        }
    } catch (...) {
        if (connection_value.protocol_ != http_client_connection::protocol_type::http2) {
            connection_value.close();
            // exchange.run() has joined its child operations, so no I/O
            // still borrows these failed exchange buffers.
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
    switch (state_value.transport_) {
        case http_client_response_transport::http2:
#ifdef RUVIA_ENABLE_HTTP2
            if (auto* const found = find_connection(state_value)) {
                const auto error = malformed ? http2_error_code::protocol_error : http2_error_code::cancel;
                auto& conn = *found;
                if (conn.generation_ == state_value.connection_generation_ && error == http2_error_code::protocol_error && state_value.stream_id_ != 0) {
                    conn.http2_.submit_reset(state_value.stream_id_, error);
                }
                if (state_value.request_id_ != 0) {
                    conn.cancel_http2_stream(state_value.request_id_, client_abort_reason::cancelled, error);
                }
                // A retry may be waiting for the old session without a
                // registered stream. Wake it to observe this abandonment.
                conn.http2_.state_signal().notify();
            }
#endif
            break;
        case http_client_response_transport::http3:
#ifdef RUVIA_ENABLE_HTTP3
            if (auto* const conn = find_http3_connection(state_value)) {
                conn->abandon(state_value, malformed);
            }
#endif
            break;
        case http_client_response_transport::unassigned:
        case http_client_response_transport::http1:
            if (state_value.cancellation_id_ != 0) {
                auto* const conn = find_connection(state_value);
                if (conn == nullptr || !conn->cancel_by_id(state_value.cancellation_id_)) {
                    cancel_operation_by_id(state_value.cancellation_id_);
                }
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
    // Only TLS-authenticated responses, for requests that may use HTTP/3 beside
    // a TCP version, advertise alternatives. Entries are keyed by the actual
    // route, so an alias without a fixed origin learns them per destination.
    if (!can_observe_alt_svc(route)) {
        return;
    }
    const auto names_route = [&route](const alternative_service& service) noexcept {
        return service.route_port_ == route.dial_port_ && http_ascii_equals_ignore_case(service.route_host_, route.dial_host_) && http_ascii_equals_ignore_case(service.server_name_, route.server_name_);
    };
    // The route's failed alternatives stay unavailable across a re-advertisement.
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
            // Reserve before extraction: moving and compacting the entries
            // cannot then fail halfway through retiring the route.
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
                // Only response fields carry a message age; ALTSVC frames do not.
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
                // RFC 7838 §3 lists alternatives in server preference order.
                // Evict only from the prefix belonging to other routes.
                const auto unrelated_end = alternative_services_.begin() + static_cast<std::ptrdiff_t>(unrelated);
                alternative_services_.erase(std::ranges::min_element(alternative_services_.begin(), unrelated_end, {}, &alternative_service::used_));
                --unrelated;
            }
            alternative_service entry{.route_host_ = std::string(route.dial_host_), .route_port_ = route.dial_port_, .server_name_ = std::string(route.server_name_), .host_ = std::string(advertised_host), .port_ = port, .expires_ = expires, .used_ = ++alternative_clock_};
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
    return find_connection_slot(http3_connections_, state_value);
}

task<bool> http_client_pool::execute_http3(const http_client_request_storage& request, const operation_deadline& timeout, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state, request_admission& admission) {
    require_open();
    const auto& route = request.route();
    const auto& versions = route.versions_;
    if (!versions.http3_) {
        co_return false;
    }
    // HTTP/3 alone dials the route; beside a TCP version it follows only an
    // Alt-Svc this route advertised, and Upgrade stays on HTTP/1.1.
    const bool required = !versions.http1_ && !versions.http2_;
    // A route belongs to the owning request, but another response can replace
    // the Alt-Svc cache across suspension. Only an advertised endpoint needs
    // its own snapshot; TLS always verifies the route's server name.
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
    http3_client_connection* selected = nullptr;
    {
        admission_waiter waiter(*this, state, stop);
        for (;;) {
            throw_if_admission_ended(stop, state);
            if (!fresh) {
                const auto bucket_key = make_http_origin_pool_key_view(http_scheme::https, origin_pool_key_host(route.server_name_, host), port, config_.tls_profile_id());
                if (const auto bucket_it = origin_buckets_.find(bucket_key); bucket_it != origin_buckets_.end()) {
                    for (const std::size_t slot_index : bucket_it->second.http3_slots_) {
                        auto* const owner = http3_connections_[slot_index].get();
                        if (owner != nullptr && owner->serves(host, port, route.server_name_) && (owner->available() != 0 || owner->connecting())) {
                            selected = owner;
                            break;
                        }
                    }
                }
            }
            if (selected == nullptr && admits_new_connection()) {
                if (!http3_tls_) {
                    http3_tls_ = std::make_unique<http3_client_tls>(*this);
                }
                selected = emplace_connection_slot(http3_connections_, fresh, [&](std::size_t index, std::uint64_t serial) {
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
    const auto used = co_await selected->execute(request, !required, alt_used, timeout, acquire_timeout, stop, state);
    if (!used) {
        // RFC 7838 section 2.4: the request falls back to TCP, and the failed
        // alternative is not tried again for a while.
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
            http_tunnel_input result{{}, false};
            result.bytes_.swap(state.buffered_);
            state.shrink_body_in_flight();
            result.bytes_.erase(0, std::exchange(state.offset_, 0));
            state.notify_producer_space();
            co_return result;
        }
        if (!state.pending_.empty()) {
            http_tunnel_input result{{}, false};
            result.bytes_.swap(state.pending_);
            state.shrink_body_in_flight();
            release_response_data(state);
            co_return result;
        }
        if (state.http3_datagrams_ && !state.http3_datagrams_->empty()) {
            http_tunnel_input result{std::move(state.http3_datagrams_->front()), true};
            state.http3_datagram_bytes_ -= result.bytes_.size();
            state.datagram_reservation_.shrink_to(state.http3_datagram_bytes_);
            state.http3_datagrams_->pop_front();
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
    auto* const connection_value = state.tunnel_ && state.transport_ == http_client_response_transport::http3 ? find_http3_connection(state) : nullptr;
    if (connection_value == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 tunnel output closed");
    }
    auto lane = acquire_operation_lane(state.tunnel_->output_.operation_active_, "HTTP/3 tunnel output is already active");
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
        // Connections may be created or reclaimed while one migrates: each is
        // found again by position and serial.
        std::vector<std::pair<std::size_t, std::uint64_t>> active;
        for (std::size_t index = 0; index != self->http3_connections_.size(); ++index) {
            if (self->http3_connections_[index] && self->http3_connections_[index]->active()) {
                active.emplace_back(index, self->http3_connections_[index]->serial());
            }
        }
        bool migrated = false;
        for (const auto& [index, serial] : active) {
            if (index < self->http3_connections_.size() && self->http3_connections_[index] && self->http3_connections_[index]->serial() == serial && self->http3_connections_[index]->active()) {
                co_await self->http3_connections_[index]->migrate(local_address, port, timeout, cancellation);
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

void http_client_worker_limits::join(http_client_pool& pool) {
    if (std::ranges::find(pools_, &pool) == pools_.end()) {
        pools_.push_back(&pool);
    }
}

void http_client_worker_limits::leave(http_client_pool& pool) noexcept {
    std::erase(pools_, &pool);
}

void http_client_worker_limits::enforce_idle_limits() noexcept {
    enforce_idle_limit(false, max_idle_http1_);
    enforce_idle_limit(true, max_idle_multiplexed_);
}

void http_client_worker_limits::enforce_idle_limit(bool multiplexed, std::size_t maximum) noexcept {
    const auto total = [this, multiplexed] {
        std::size_t count = 0;
        for (const auto* pool : pools_) {
            count += pool->idle_count(multiplexed);
        }
        return count;
    };
    if (total() <= maximum) {
        return;
    }
    // Pool counters are upper bounds; recount before closing anything.
    for (auto* pool : pools_) {
        pool->recount_idle();
    }
    for (auto remaining = total(); remaining > maximum; --remaining) {
        http_client_pool* oldest = nullptr;
        std::optional<std::uint64_t> oldest_order;
        for (auto* pool : pools_) {
            const auto order = pool->least_recent_idle(multiplexed);
            if (order && (!oldest_order || *order < *oldest_order)) {
                oldest = pool;
                oldest_order = order;
            }
        }
        if (oldest == nullptr || !oldest->close_least_recent_idle(multiplexed)) {
            return;
        }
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
    return {.result_budget_ = std::make_shared<http_client_result_budget_domain>(config.result_budget_), .limits_ = std::make_shared<http_client_worker_limits>(config)};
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
        state_value->push_response_.release(response_);
    }
    response_.release();
}
const http2_push_request& http_client_push::request() const& {
    const auto* state_value = response_.state_;
    if (state_value == nullptr || !state_value->promised_request_) {
        throw std::logic_error("push owner has moved");
    }
    if (!state_value->memory_domain().worker().is_current()) {
        throw std::logic_error("push requires its owner worker");
    }
    return *state_value->promised_request_;
}
task<tl::expected<http_client_response, http_client_failure>> http_client_push::response(operation_options operation) & {
    auto* state_value = response_.state_;
    (void)request();
    // Unlike an exchange, a push admits no second receive, even a cold one.
    if (state_value->push_response_.taken() || state_value->push_response_.has_pending_receive()) {
        throw std::logic_error("push response has already been transferred or is active");
    }
    return state_value->push_response_.receive(http_client_response(state_value), "HTTP push failed before its response head", std::move(operation));
}
}  // namespace ruvia
