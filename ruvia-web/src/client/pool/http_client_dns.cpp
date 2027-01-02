#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http3/http3_client_connection.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client_types.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"

namespace ruvia::detail {
namespace {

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
#endif

[[nodiscard]] bool resolved_to(const dns_resolve_result& result, const asio::ip::tcp::endpoint& endpoint) noexcept {
    if (result.literal_) {
        return *result.literal_ == endpoint;
    }
    return std::ranges::any_of(result.addresses_, [&endpoint](const auto& entry) {
        return entry.endpoint() == endpoint;
    });
}

}  // namespace

std::vector<ip_endpoint> http_client_pool::dns_snapshot() const {
    require_fixed_dial();
    std::vector<ip_endpoint> result;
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
            throw client_failure_exception(make_error_code(http_client_errc::resolve_failed), "HTTP dial address rejected");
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

// Validation invokes application code. Finish it and recheck any outstanding
// operation and snapshot revision before publishing the validated answer.
void http_client_pool::install_addresses(dns_resolve_result result, dns_update_policy policy) {
    if (result.error_ || (!result.literal_ && result.addresses_.empty())) {
        throw client_failure_exception(make_error_code(http_client_errc::resolve_failed), "HTTP DNS resolution failed");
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

void http_client_pool::update_dns(std::span<const ip_endpoint> addresses) {
    const auto require_writable = [this] {
        require_accepting();
        if (closing_) {
            throw std::system_error(make_error_code(http_client_errc::closing), "HTTP client pool is closed");
        }
    };
    require_writable();
    require_fixed_dial();
    if (addresses.empty()) {
        throw std::invalid_argument("HTTP DNS snapshot must not be empty");
    }
    const auto endpoint_from_address = [](const ip_endpoint& value) {
        const auto port = value.port().value();
        if (port == 0) {
            throw std::invalid_argument("HTTP DNS snapshot requires numeric addresses and positive ports");
        }
        return asio::ip::tcp::endpoint(to_asio_address(value.address()), port);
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
    if (config_.address_validator_) {
        const auto revision = dns_revision_;
        validate_addresses(result);
        require_writable();
        if (revision != dns_revision_) {
            return;
        }
    }
    install_addresses(std::move(result));
}

task<dns_resolve_result> http_client_pool::resolve_addresses(std::string_view host, port_number port, dns_resolver& resolver, const operation_deadline& timeout, const client_request_execution& execution) {
    const bool primary = is_primary_dial(config_, host, port.value());
    dns_resolve_result result;
    const auto revision = dns_revision_;
    const bool cached = primary && (dns_addresses_.literal_ || !dns_addresses_.addresses_.empty());
    if (!cached) {
        result = co_await resolver.resolve(host, port, timeout, dns_stop_.token());
    }
    // A validator can replace the snapshot synchronously. Iterate a stable
    // answer and never overwrite an update made during lookup or validation.
    if (cached || (primary && revision != dns_revision_)) {
        result = dns_addresses_;
    } else if (result.error_) {
        co_return result;
    }
    const auto validate_dial = [&] {
        const auto validating = dns_revision_;
        validate_addresses(result);
        require_open();
        if (execution.stop_.stop_requested() || execution.response_.flags_.abandoned_) {
            throw_http_client_wait_failure(wait_status::cancelled, "HTTP DNS resolution");
        }
        if (timeout.expired()) {
            throw_http_client_wait_failure(wait_status::timed_out, "HTTP DNS resolution");
        }
        // A synchronous update_dns() already validated the replacement.
        // Use it for this dial too, without re-entering the validator.
        if (primary && validating != dns_revision_) {
            result = dns_addresses_;
        }
    };
    validate_dial();
    if (primary && !cached && revision == dns_revision_) {
        install_addresses(result);
    }
    if (auto* websocket = execution.request_.websocket()) {
        for (;;) {
            const auto opening_revision = dns_revision_;
            co_await acquire_websocket_opening(websocket->opening_, result, execution);
            if (!primary || opening_revision == dns_revision_) {
                break;
            }
            release_websocket_opening(websocket->opening_);
            result = dns_addresses_;
            validate_dial();
        }
    }
    co_return result;
}

http_client_pool::dns_operation::dns_operation(http_client_pool& pool) noexcept :
    pool_(pool) {
    ++pool_.dns_active_;
}

http_client_pool::dns_operation::~dns_operation() {
    if (--pool_.dns_active_ == 0) {
        pool_.dns_changed_.notify();
    }
}

std::optional<http_client_failure> http_client_pool::dns_operation::failure(const dns_resolve_result& result, const stop_token& stop, const operation_deadline& timeout) const {
    if (pool_.closing_) {
        return http_client_failure(make_error_code(http_client_errc::closing), "HTTP client pool is closed", std::nullopt, nullptr, false);
    }
    if (stop.stop_requested() || result.error_ == asio::error::operation_aborted) {
        return http_client_failure(std::make_error_code(std::errc::operation_canceled), "HTTP DNS resolution cancelled", std::nullopt, nullptr, false);
    }
    if (timeout.expired() || result.error_ == asio::error::timed_out) {
        return http_client_failure(std::make_error_code(std::errc::timed_out), "HTTP DNS resolution timed out", std::nullopt, nullptr, false);
    }
    if (result.error_ == asio::error::no_buffer_space) {
        return http_client_failure(make_error_code(http_client_errc::queue_full), "HTTP DNS resolution blocking pool queue full", std::nullopt, nullptr, false);
    }
    if (result.error_ || (!result.literal_ && result.addresses_.empty())) {
        return http_client_failure(make_error_code(http_client_errc::resolve_failed), "HTTP DNS resolution failed", std::nullopt, nullptr, false);
    }
    return std::nullopt;
}

task<tl::expected<void, http_client_failure>> http_client_pool::refresh_dns(std::shared_ptr<http_client_pool> self, operation_options options, stop_token host_stop) {
    try {
        self->require_accepting();
        if (self->closing_) {
            co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::closing), "HTTP client pool is closed", std::nullopt, nullptr, false));
        }
        const dns_operation lease(*self);
        dns_resolver resolver(self->worker_);
        const linked_operation_options linked(options, host_stop, self->dns_stop_.token());
        const stop_token& cancellation = linked.options().stop_token_;
        const operation_deadline timeout(options.timeout_.has_value() ? options.timeout_ : self->config_.connect_timeout_);
        const auto revision = self->dns_revision_;
        auto result = co_await resolver.resolve(self->config_.dial_host_, port_number(self->config_.dial_port_), timeout, {.mode_ = dns_resolve_mode::refresh}, cancellation);
        if (auto failure = lease.failure(result, cancellation, timeout)) {
            co_return tl::unexpected(std::move(*failure));
        }
        if (revision == self->dns_revision_ && self->config_.address_validator_) {
            self->validate_addresses(result);
            if (auto failure = lease.failure(result, cancellation, timeout)) {
                co_return tl::unexpected(std::move(*failure));
            }
        }
        if (revision == self->dns_revision_) {
            self->install_addresses(std::move(result));
        }
        co_return tl::expected<void, http_client_failure>{};
    } catch (client_failure_exception& error) {
        co_return tl::unexpected(std::move(error).take_failure());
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
            auto result = co_await resolver.resolve(host, port, timeout, {.mode_ = dns_resolve_mode::refresh}, dns_stop_.token());
            if (closing_ || timeout.expired() || result.error_ || (!result.literal_ && result.addresses_.empty())) {
                continue;
            }
            if (is_primary_dial(config_, host, port)) {
                if (revision == dns_revision_) {
                    try {
                        validate_addresses(result);
                        if (!closing_ && !timeout.expired() && revision == dns_revision_) {
                            install_addresses(std::move(result), dns_update_policy::retire_missing);
                        }
                    } catch (const client_failure_exception&) {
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

}  // namespace ruvia::detail
