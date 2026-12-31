#include <algorithm>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <asio/ip/tcp.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http3/http3_client_connection.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client_types.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"

namespace ruvia::detail {
namespace {

// Zero-allocation awaiter unpacking dns_resolve_operation without introducing
// an extra coroutine frame on the asynchronous path.
class await_dns_resolve final {
public:
    explicit await_dns_resolve(dns_resolve_operation&& operation) :
        immediate_(std::holds_alternative<dns_resolve_result>(operation)) {
        if (immediate_) {
            ::new (static_cast<void*>(std::addressof(storage_.immediate_))) dns_resolve_result(std::move(std::get<dns_resolve_result>(operation)));
        } else {
            ::new (static_cast<void*>(std::addressof(storage_.pending_))) task_awaiter<dns_resolve_result>(std::move(std::get<task<dns_resolve_result>>(operation)).operator co_await());
        }
    }
    await_dns_resolve(const await_dns_resolve&) = delete;
    await_dns_resolve& operator=(const await_dns_resolve&) = delete;
    await_dns_resolve(await_dns_resolve&&) = delete;
    await_dns_resolve& operator=(await_dns_resolve&&) = delete;
    ~await_dns_resolve() {
        if (immediate_) {
            storage_.immediate_.~dns_resolve_result();
        } else {
            storage_.pending_.~task_awaiter();
        }
    }

    [[nodiscard]] bool await_ready() const noexcept {
        return immediate_ || storage_.pending_.await_ready();
    }
    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) {
        return storage_.pending_.await_suspend(continuation);
    }
    [[nodiscard]] dns_resolve_result await_resume() {
        if (immediate_) {
            return std::move(storage_.immediate_);
        }
        return storage_.pending_.await_resume();
    }

private:
    union storage_type {
        storage_type() noexcept {}
        ~storage_type() {}
        dns_resolve_result immediate_;
        task_awaiter<dns_resolve_result> pending_;
    };

    bool immediate_;
    storage_type storage_;
};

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

void http_client_pool::install_addresses(dns_resolve_result result, dns_update_policy policy) {
    validate_addresses(result);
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
    require_accepting();
    require_fixed_dial();
    if (closing_) {
        throw std::system_error(make_error_code(http_client_errc::closing), "HTTP client pool is closed");
    }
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
    install_addresses(std::move(result));
}

task<dns_resolve_result> http_client_pool::resolve_addresses(std::string_view host, port_number port, dns_resolver& resolver, const operation_deadline& timeout, const client_request_execution& execution) {
    const bool primary = is_primary_dial(config_, host, port.value());
    dns_resolve_result result;
    if (primary && (dns_addresses_.literal_ || !dns_addresses_.addresses_.empty())) {
        validate_addresses(dns_addresses_);
        result = dns_addresses_;
    } else {
        const auto revision = dns_revision_;
        result = co_await await_dns_resolve(resolver.resolve(host, port, timeout, dns_stop_.token()));
        if (primary && revision != dns_revision_) {
            validate_addresses(dns_addresses_);
            result = dns_addresses_;
        } else if (result.error_) {
            co_return result;
        } else if (primary) {
            install_addresses(result);
        } else {
            validate_addresses(result);
        }
    }
    if (auto* websocket = execution.request_.websocket()) {
        for (;;) {
            const auto revision = dns_revision_;
            co_await acquire_websocket_opening(websocket->opening_, result, execution);
            if (!primary || revision == dns_revision_) {
                break;
            }
            release_websocket_opening(websocket->opening_);
            validate_addresses(dns_addresses_);
            result = dns_addresses_;
        }
    }
    co_return result;
}

task<tl::expected<void, http_client_failure>> http_client_pool::refresh_dns(std::shared_ptr<http_client_pool> self, operation_options options, stop_token host_stop) {
    self->require_fixed_dial();
    try {
        self->require_accepting();
        if (self->closing_) {
            co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::closing), "HTTP client pool is closed", std::nullopt, nullptr, false));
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
        const operation_deadline timeout(options.timeout_.has_value() ? options.timeout_ : self->config_.connect_timeout_);
        const auto revision = self->dns_revision_;
        auto result = co_await await_dns_resolve(resolver.resolve(self->config_.dial_host_, port_number(self->config_.dial_port_), timeout, {.mode_ = dns_resolve_mode::refresh}, cancellation));
        if (cancellation.stop_requested()) {
            co_return tl::unexpected(http_client_failure(std::make_error_code(std::errc::operation_canceled), "HTTP DNS refresh cancelled", std::nullopt, nullptr, false));
        }
        if (timeout.expired()) {
            co_return tl::unexpected(http_client_failure(std::make_error_code(std::errc::timed_out), "HTTP DNS refresh timed out", std::nullopt, nullptr, false));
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
            auto result = co_await await_dns_resolve(resolver.resolve(host, port, timeout, {.mode_ = dns_resolve_mode::refresh}, dns_stop_.token()));
            if (closing_ || result.error_ || (!result.literal_ && result.addresses_.empty())) {
                continue;
            }
            if (is_primary_dial(config_, host, port)) {
                if (revision == dns_revision_) {
                    try {
                        install_addresses(std::move(result), dns_update_policy::retire_missing);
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
