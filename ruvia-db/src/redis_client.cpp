#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <asio/ssl/context.hpp>

#include "config_validation.h"
#include "redis_pool.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/client_lifecycle.h"
#include "ruvia/client_tls.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/worker_capability.h"

namespace ruvia::detail {

redis_config_storage::redis_config_storage(const redis_config& config) :
    port_(config.port_),
    tls_(config.tls_),
    database_(config.database_),
    pool_size_per_worker_(config.pool_size_per_worker_.value()),
    blocking_pool_size_per_worker_(config.blocking_pool_size_per_worker_.value()),
    connect_timeout_(config.connect_timeout_),
    command_timeout_(config.command_timeout_),
    acquire_timeout_(config.acquire_timeout_),
    max_reply_bytes_(config.max_reply_bytes_ ? std::optional<std::size_t>(config.max_reply_bytes_->value()) : std::nullopt),
    max_array_depth_(config.max_array_depth_.value()),
    tcp_(config.tcp_),
    subscription_ping_interval_(config.subscription_ping_interval_),
    protocol_version_(config.protocol_version_) {
    validate_client_origin_host(config.host_, "redis host must not be empty", "redis host is invalid");
    ensure_non_zero_port(port_.value(), "redis port must not be zero");
    ensure_positive_optional_durations("configured redis timeouts must be greater than zero", connect_timeout_, command_timeout_, acquire_timeout_);
    validate_client_tcp_config(tcp_);
    ensure_positive_optional_duration(subscription_ping_interval_, "redis subscription ping interval must be greater than zero");
    if (protocol_version_ && *protocol_version_ != redis_protocol_version::resp2 && *protocol_version_ != redis_protocol_version::resp3) {
        throw std::invalid_argument("redis protocol version is invalid");
    }
    host_ = config.host_;
    username_ = config.username_;
    password_ = config.password_;
}

redis_registry::redis_registry(asio::io_context& io_context, std::span<const redis_definition_type> redis, worker_ref worker_value) :
    runtimes_(),
    alias_index_() {
    if (!worker_value.valid()) {
        throw std::invalid_argument("redis registry requires a valid worker");
    }
    validate_capability_aliases(redis, "redis alias must not be empty", "duplicate redis alias");
    alias_index_.build(redis);
    runtimes_.reserve(redis.size());
    for (const auto& definition : redis) {
        runtimes_.push_back(std::make_unique<redis_client_runtime>(io_context, worker_value, definition.config_));
    }
}

redis_registry::~redis_registry() = default;

task<void> redis_registry::connect(operation_options options) {
    options.timeout_ = operation_deadline(options.timeout_).timeout();
    for (auto& entry : runtimes_) {
        co_await entry->connect(options);
    }
}

void redis_registry::close_now() noexcept {
    for (auto& entry : runtimes_) {
        entry->close_now();
    }
}

task<void> redis_registry::join() {
    for (auto& entry : runtimes_) {
        co_await entry->join();
    }
}

bool redis_registry::empty() const noexcept {
    return runtimes_.empty();
}

redis_executor redis_registry::get(operation_scope& operation_scope, request_io_metrics* io_metrics) const {
    const auto default_pool_index = alias_index_.default_index();
    if (!default_pool_index.has_value()) {
        throw redis_error(backend_error_code::not_configured, "default redis is not configured");
    }
    return runtimes_[*default_pool_index]->executor(operation_scope, io_metrics);
}

redis_executor redis_registry::get(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics) const {
    return runtime_for(alias).executor(operation_scope, io_metrics);
}

redis_client_runtime& redis_registry::runtime_for(std::string_view alias) const {
    if (const auto match = alias_index_.find(alias)) {
        return *runtimes_[*match];
    }
    throw redis_error(backend_error_code::not_configured, "redis is not configured");
}

redis_client_runtime::redis_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, redis_config_storage config) :
    config_(std::move(config)),
    worker_(worker_value),
    tls_context_(asio::ssl::context::tls_client),
    general_(io_context, config_, tls_context_, config_.command_timeout_, config_.pool_size_per_worker_, worker_, true),
    // Blocking waits have their own deadlines; ordinary command timeouts
    // must not interrupt a finite long wait or an explicitly cancelled wait.
    blocking_(io_context, config_, tls_context_, std::nullopt, config_.blocking_pool_size_per_worker_, worker_, false),
    subscriptions_(io_context, tls_context_, config_, worker_) {}

redis_client_runtime::~redis_client_runtime() = default;

task<void> redis_client_runtime::connect(operation_options options) {
    const auto timeout = operation_deadline(options.timeout_).constrained_by(config_.connect_timeout_);
    const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = options.stop_token_}, preparation_stop_.token());
    if (config_.tls_.mode_ != client_tls_mode::disabled) {
        std::optional<client_tls_config_storage> prepared;
        std::exception_ptr failure;
        try {
            prepared.emplace(co_await prepare_client_tls_config(worker_, config_.tls_, linked.options()));
        } catch (...) {
            failure = std::current_exception();
        }
        if (preparation_stop_.stop_requested()) {
            throw redis_error(backend_error_code::closing, "redis client is closing");
        }
        if (options.stop_token_.stop_requested()) {
            throw redis_error(backend_error_code::cancelled, "redis connection cancelled");
        }
        if (timeout.expired()) {
            throw redis_error(backend_error_code::timeout, "redis connection timed out");
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
        configure_client_tls_context(*tls_context_.native_handle(), *prepared);
        config_.tls_ = std::move(*prepared);
    }
    // Every pool slot uses the same absolute startup budget.
    co_await general_.connect({.timeout_ = timeout.timeout(), .stop_token_ = options.stop_token_});
}

void redis_client_runtime::close_now() noexcept {
    preparation_stop_.request_stop();
    general_.close_now();
    blocking_.close_now();
    subscriptions_.close_now();
}

task<void> redis_client_runtime::join() {
    co_await general_.join();
    co_await blocking_.join();
    co_await subscriptions_.join();
}

redis_executor redis_client_runtime::executor(operation_scope& scope, request_io_metrics* io_metrics) {
    return redis_executor(*this, scope, io_metrics);
}

redis_executor redis_client_runtime::executor(operation_scope& scope, operation_options options) {
    return redis_executor(*this, scope, std::move(options));
}

class redis_client_state final : public std::enable_shared_from_this<redis_client_state> {
public:
    redis_client_state(event_loop loop, const redis_config& config);

    redis_client_state(const redis_client_state&) = delete;
    redis_client_state& operator=(const redis_client_state&) = delete;

    [[nodiscard]] client_lifecycle<redis_client_state>& lifecycle() noexcept {
        return *lifecycle_;
    }
    void init_lifecycle() {
        lifecycle_.emplace(*this, loop_);
    }
    [[nodiscard]] redis_executor executor();

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class client_lifecycle<redis_client_state>;
    static constexpr std::string_view client_name{"redis"};
    [[noreturn]] static void throw_not_ready();
    [[nodiscard]] redis_client_runtime& backend() noexcept {
        return runtime_;
    }

    event_loop loop_;
    worker_ref worker_;
    redis_client_runtime runtime_;
    // Retires scopes before backend storage is destroyed.
    std::optional<client_lifecycle<redis_client_state>> lifecycle_;
};
redis_client_state::redis_client_state(event_loop loop, const redis_config& config) :
    loop_(client_lifecycle<redis_client_state>::require_loop(std::move(loop))),
    worker_(loop_.worker()),
    runtime_(asio_context(loop_), worker_, redis_config_storage(config)) {}

void redis_client_state::throw_not_ready() {
    throw std::logic_error("redis client is not connected");
}

redis_executor redis_client_state::executor() {
    lifecycle().require_ready();
    // Unbounded blocking commands/subscriptions require an explicit lifetime.
    // Use the client's lifetime as the default, not as an extra user source.
    // A with_options() token replaces it; runtime_.close_now() independently
    // cancels all command pools and subscriptions during client shutdown.
    return runtime_.executor(lifecycle().operation_scope(), {.stop_token_ = lifecycle().token()});
}

}  // namespace ruvia::detail

namespace ruvia {

redis_client::redis_client(event_loop loop, const redis_config& config) :
    state_(std::make_shared<detail::redis_client_state>(std::move(loop), config)) {
    state_->init_lifecycle();
}

redis_client::~redis_client() {
    state_->lifecycle().request_stop();
}

task<void> redis_client::connect(operation_options options) & {
    return state_->lifecycle().connect(std::move(options));
}

redis_executor redis_client::executor() const& {
    return state_->executor();
}

void redis_client::request_stop() noexcept {
    state_->lifecycle().request_stop();
}

task<void> redis_client::shutdown() & {
    return state_->lifecycle().shutdown();
}

const worker_ref& redis_client::worker() const& noexcept {
    return state_->worker();
}

}  // namespace ruvia
