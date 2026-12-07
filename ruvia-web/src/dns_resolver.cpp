#include "ruvia/dns_resolver.h"

#include <array>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>

#include "ruvia/blocking_pool.h"
#include "ruvia/decimal_text.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

struct dns_resolver::query final {
    std::string host_;
    std::uint16_t port_;

    [[nodiscard]] dns_resolve_result operator()() const {
        asio::io_context io;
        asio::ip::tcp::resolver resolver(io);
        std::array<char, max_decimal_size> digits;
        const auto service = format_decimal(digits, port_);
        dns_resolve_result result;
        result.addresses_ = resolver.resolve(host_, service, result.error_);
        return result;
    }
};

struct dns_resolver::query_state final {
    explicit query_state(const worker_ref& worker) :
        worker_(worker) {
        operations_.bind_worker(worker);
    }
    [[nodiscard]] task<dns_resolve_result> resolve(std::string host, std::uint16_t port, operation_deadline timeout, stop_token stop);
    const worker_ref& worker_;
    std::optional<stop_source> stop_;
    operation_scope operations_;
};

dns_resolver::dns_resolver(const worker_ref& worker) noexcept :
    worker_(&worker) {}

dns_resolver::~dns_resolver() = default;

dns_resolver::dns_resolver(dns_resolver&& other) noexcept :
    worker_(other.worker_) {
    if (other.state_ && other.state_->stop_) {
        std::terminate();
    }
    state_ = std::move(other.state_);
}

dns_resolver& dns_resolver::operator=(dns_resolver&& other) noexcept {
    if ((state_ && state_->stop_) || (other.state_ && other.state_->stop_)) {
        std::terminate();
    }
    worker_ = other.worker_;
    state_ = std::move(other.state_);
    return *this;
}

task<dns_resolve_result> dns_resolver::resolve_query(std::string host, std::uint16_t port, operation_deadline timeout, stop_token stop) {
    // Only a hostname needs address-stable cancellation and cold task state.
    if (!state_) {
        state_ = std::make_unique<query_state>(*worker_);
    }
    return state_->operations_.attach(state_->resolve(std::move(host), port, timeout, std::move(stop)));
}

task<dns_resolve_result> dns_resolver::query_state::resolve(std::string host, std::uint16_t port, operation_deadline timeout, stop_token stop) {
    if (stop_) {
        throw std::logic_error("host resolver already has a pending query");
    }
    stop_.emplace();
    struct reset_stop final {
        std::optional<stop_source>& stop_;
        ~reset_stop() {
            stop_.reset();
        }
    } guard{stop_};
    const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = std::move(stop)}, stop_->token());
    auto result = co_await run_blocking(worker_, query{std::move(host), port}, linked.options());
    switch (result.status()) {
        case blocking_status::completed:
        case blocking_status::failed:
            co_return std::move(result).take_value();
        case blocking_status::timed_out:
            co_return dns_resolve_result{.error_ = asio::error::timed_out};
        case blocking_status::queue_full:
            co_return dns_resolve_result{.error_ = asio::error::no_buffer_space};
        default:
            co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
    }
}

void dns_resolver::cancel() noexcept {
    if (state_ && state_->stop_) {
        state_->stop_->request_stop();
    }
}

bool client_host_needs_lookup(std::string_view host) {
    return !try_parse_asio_ip_address(host).has_value();
}

void require_client_host_lookup(std::string_view host, const worker_ref& worker) {
    if (worker.blocking_pool() == nullptr && client_host_needs_lookup(host)) {
        throw std::invalid_argument("a DNS host requires an event loop with a blocking pool");
    }
}

}  // namespace ruvia
