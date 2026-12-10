#include "ruvia/http_client.h"

#include <algorithm>
#include <cstddef>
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
#include <utility>

#include <asio/io_context.hpp>

#include "http_client_config_storage.h"
#include "http_client_pool.h"
#include "http_client_registry.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/client_lifecycle.h"
#include "ruvia/client_tls.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "tls.h"

namespace ruvia::detail {
namespace {

// Reject invalid aliases before any pool or alias-index storage is allocated.
template <typename config_type>
void validate_http_client_configs(std::span<const config_type> definitions) {
    validate_capability_aliases(definitions, "HTTP client alias must not be empty", "duplicate HTTP client alias");
}

}  // namespace

struct http_client_registry::origin_preparation final {
    origin_preparation(const http_client_config& source, stop_token owner_stop, stop_token user_stop) :
        alias_(source.alias_.view()),
        config_(source),
        cancellation_{owner_stop, user_stop} {
    }

    std::string alias_;
    http_client_config_storage config_;
    stop_group cancellation_;
};

http_client_registry::http_client_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const http_client_definition_type> definitions, const http_client_worker_services& services) :
    io_context_(io_context),
    worker_(worker_value),
    services_(services),
    retirements_(worker_),
    preparations_(worker_) {
    validate_http_client_configs(definitions);
    initialize(definitions);
}

http_client_registry::http_client_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const http_client_config> configs, const http_client_worker_services& services) :
    io_context_(io_context),
    worker_(worker_value),
    services_(services),
    retirements_(worker_),
    preparations_(worker_) {
    validate_http_client_configs(configs);
    initialize(configs);
}

template <typename config_type>
void http_client_registry::initialize(std::span<const config_type> configs) {
    aliases_.reserve(configs.size());
    for (const auto& config : configs) {
        auto pool = std::make_shared<http_client_pool>(io_context_, worker_, startup_config(config), services_);
        const std::string_view alias_view(config.alias_);
        const auto pos = std::ranges::lower_bound(aliases_, alias_view, std::less<>{}, &alias_binding::alias_);
        aliases_.insert(pos, alias_binding{std::string(alias_view), std::move(pool), next_origin_order_++});
    }
    commit_origin_index(build_origin_index());
}

http_client_registry::~http_client_registry() = default;

http_client_config_storage http_client_registry::startup_config(const http_client_definition_type& definition) {
    // Definitions own paths and share successfully prepared TLS material.
    return http_client_config_storage(definition.config_);
}

http_client_config_storage http_client_registry::startup_config(const http_client_config& config) {
    return http_client_config_storage(config);
}

void http_client_registry::require_mutable() const {
    if (!worker_.is_current()) {
        throw std::logic_error("HTTP client origins must be changed on their bound worker");
    }
    if (closing_ || !worker_.accepting()) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client registry is closing", std::nullopt, nullptr, false);
    }
}

task<void> http_client_registry::upsert(const http_client_config& config, operation_options options) {
    require_mutable();
    validate_capability_alias(config.alias_.view(), "HTTP client alias must not be empty");
    auto input = std::make_unique<origin_preparation>(config, preparation_stop_.token(), options.stop_token_);
    return preparations_.attach(prepare_origin(std::move(input), std::move(options)));
}

void http_client_registry::require_prepared(stop_token stop, const operation_deadline& timeout) const {
    require_mutable();
    if (stop.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP origin update cancelled", std::nullopt, nullptr, false);
    }
    if (timeout.expired()) {
        throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP origin update deadline expired", std::nullopt, nullptr, false);
    }
}

task<void> http_client_registry::prepare_origin(preparation_owner_type input, operation_options options) {
    const operation_deadline timeout(options.timeout_);
    const auto stop = input->cancellation_.token();
    require_prepared(stop, timeout);
    if (input->config_.scheme_ == http_scheme::https) {
        std::exception_ptr failure;
        try {
            input->config_.tls_ = co_await prepare_client_tls_config(worker_, std::move(input->config_.tls_), {.timeout_ = timeout.timeout(), .stop_token_ = stop});
        } catch (...) {
            failure = std::current_exception();
        }
        // Cancellation cannot interrupt an OpenSSL file read. Join it first,
        // then decide whether the completed candidate may still be published.
        require_prepared(stop, timeout);
        if (failure) {
            std::rethrow_exception(failure);
        }
    }
    auto replacement = std::make_shared<http_client_pool>(io_context_, worker_, std::move(input->config_), services_);
    require_prepared(stop, timeout);
    publish(std::move(input->alias_), std::move(replacement));
}

void http_client_registry::publish(std::string alias, pool_owner_type replacement) {
    const auto position = std::ranges::lower_bound(aliases_, std::string_view(alias), std::less<>{}, &alias_binding::alias_);
    if (position != aliases_.end() && position->alias_ == alias) {
        auto next_index = build_origin_index(&*position, &replacement, nullptr);
        auto joining = position->pool_->join();
        retirements_.spawn(retire_origin(position, std::move(replacement), std::move(next_index), std::move(joining)));
        return;
    }
    if (next_origin_order_ == (std::numeric_limits<std::size_t>::max)()) {
        throw std::length_error("HTTP client origin registration order is exhausted");
    }
    alias_binding binding{std::move(alias), std::move(replacement), next_origin_order_};
    auto next_index = build_origin_index(nullptr, nullptr, &binding);
    const auto insert_offset = static_cast<std::ptrdiff_t>(position - aliases_.begin());
    aliases_.reserve(aliases_.size() + 1);
    aliases_.insert(aliases_.begin() + insert_offset, std::move(binding));
    ++next_origin_order_;
    commit_origin_index(std::move(next_index));
}

bool http_client_registry::remove(std::string_view alias) {
    require_mutable();
    validate_capability_alias(alias, "HTTP client alias must not be empty");
    const auto position = std::ranges::lower_bound(aliases_, alias, std::less<>{}, &alias_binding::alias_);
    if (position == aliases_.end() || position->alias_ != alias) {
        return false;
    }
    const pool_owner_type empty_pool;
    auto next_index = build_origin_index(&*position, &empty_pool, nullptr);
    auto joining = position->pool_->join();
    retirements_.spawn(retire_origin(position, {}, std::move(next_index), std::move(joining)));
    return true;
}

task<void> http_client_registry::retire_origin(alias_map_type::iterator position, pool_owner_type replacement, origin_index next_index, task<void> joining) {
    // task_scope allocates its child before starting this coroutine, and
    // next_index is built ahead of time. Everything through publication is
    // then noexcept: a failed admission changes nothing.
    auto retired = std::exchange(position->pool_, std::move(replacement));
    if (!position->pool_) {
        aliases_.erase(position);
    }
    commit_origin_index(std::move(next_index));
    retired->close_now();
    co_await std::move(joining);
}

http_client_registry::origin_index http_client_registry::build_origin_index(const alias_binding* replaced, const pool_owner_type* replacement, const alias_binding* added) const {
    origin_index index;
    const auto record = [](origin_pool_map_type& target, http_origin_pool_key key, std::size_t order, const pool_owner_type& pool) {
        auto [it, inserted] = target.try_emplace(std::move(key), origin_pool_entry{order, pool});
        if (!inserted && order < it->second.order_) {
            it->second.order_ = order;
            it->second.pool_ = pool;
        }
    };
    const auto record_pool = [&record, &index](std::size_t order, const pool_owner_type& pool) {
        if (!pool || !pool->config().fixed_origin_) {
            return;
        }
        const auto& cfg = pool->config();
        const auto host_view = origin_pool_key_host(cfg.uri_host_, cfg.dial_host_);
        record(index.pools_, make_http_origin_pool_key(cfg.scheme_, host_view, cfg.port_, cfg.tls_profile_id()), order, pool);
        record(index.fallback_pools_, http_origin_pool_key{.scheme_ = cfg.scheme_, .host_ = canonicalize_origin_host(host_view), .port_ = cfg.port_, .tls_profile_id_ = 0}, order, pool);
    };
    for (const auto& binding : aliases_) {
        const auto& pool = (&binding == replaced) ? *replacement : binding.pool_;
        record_pool(binding.order_, pool);
    }
    if (added != nullptr) {
        record_pool(added->order_, added->pool_);
    }
    return index;
}

void http_client_registry::commit_origin_index(origin_index&& next) noexcept {
    origin_pools_.swap(next.pools_);
    origin_fallback_pools_.swap(next.fallback_pools_);
    next.pools_.clear();
    next.fallback_pools_.clear();
}

void http_client_registry::close_now() noexcept {
    if (closing_) {
        return;
    }
    closing_ = true;
    preparation_stop_.request_stop();
    for (auto& binding : aliases_) {
        binding.pool_->close_now();
    }
}

task<void> http_client_registry::join() {
    close_now();
    std::exception_ptr failure;
    co_await preparations_.close_and_join();
    // Removed origins are no longer in aliases_; their retirement children own
    // the old pools until all transport drivers finish.
    try {
        co_await retirements_.join();
    } catch (...) {
        failure = std::current_exception();
    }
    for (auto& binding : aliases_) {
        try {
            co_await binding.pool_->join();
        } catch (...) {
            if (failure == nullptr) {
                failure = std::current_exception();
            }
        }
    }
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

http_client_ref http_client_registry::get_single_or_default(operation_scope& scope, stop_token host_stop) const {
    if (aliases_.size() == 1) {
        if (closing_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "http client registry is closing", std::nullopt, nullptr, false);
        }
        const auto& binding = aliases_.front();
        http_client_ref result(*binding.pool_, scope);
        result.pool_owner_ = binding.pool_;
        result.registry_ = this;
        result.host_stop_token_ = std::move(host_stop);
        return result;
    }
    return get(scope, std::move(host_stop));
}

http_client_ref http_client_registry::get(operation_scope& scope, stop_token host_stop) const {
    return get(default_capability_alias, scope, std::move(host_stop));
}

http_client_ref http_client_registry::get(std::string_view alias, operation_scope& scope, stop_token host_stop) const {
    if (closing_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "http client registry is closing", std::nullopt, nullptr, false);
    }
    const auto found = std::ranges::lower_bound(aliases_, alias, std::less<>{}, &alias_binding::alias_);
    if (found == aliases_.end() || found->alias_ != alias) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "named HTTP client is not configured", std::nullopt, nullptr, false);
    }
    http_client_ref result(*found->pool_, scope);
    result.pool_owner_ = found->pool_;
    result.registry_ = this;
    result.host_stop_token_ = std::move(host_stop);
    return result;
}

std::shared_ptr<http_client_pool> http_client_registry::find_origin(http_scheme scheme, std::string_view authority, std::uint64_t preferred_tls_profile_id) const {
    if (closing_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client registry is closing", std::nullopt, nullptr, false);
    }
    const auto parsed = parse_http_authority(authority);
    if (!parsed || parsed->host().empty() || parsed->port_kind() == http_authority_port_kind::empty) {
        return {};
    }
    const std::uint16_t default_port = scheme == http_scheme::https ? 443 : 80;
    const std::uint16_t port = parsed->effective_port(port_number(default_port)).value();
    if (port == 0) {
        return {};
    }
    if (scheme != http_scheme::https || preferred_tls_profile_id != 0) {
        const auto exact_key = make_http_origin_pool_key_view(scheme, parsed->host(), port, preferred_tls_profile_id);
        if (const auto exact_it = origin_pools_.find(exact_key); exact_it != origin_pools_.end()) {
            return exact_it->second.pool_;
        }
    }
    if (scheme == http_scheme::https) {
        const auto fallback_key = http_origin_pool_key_view{.scheme_ = scheme, .host_ = strip_ipv6_brackets(parsed->host()), .port_ = port, .tls_profile_id_ = 0};
        if (const auto fallback_it = origin_fallback_pools_.find(fallback_key); fallback_it != origin_fallback_pools_.end()) {
            return fallback_it->second.pool_;
        }
    }
    if (!parsed->host().empty() && (parsed->host().front() == '[' || parsed->host().find('%') != std::string_view::npos)) {
        std::optional<origin_pool_entry> exact_match;
        std::optional<origin_pool_entry> fallback_match;
        for (const auto& binding : aliases_) {
            if (!binding.pool_ || !binding.pool_->config().fixed_origin_) {
                continue;
            }
            const auto& cfg = binding.pool_->config();
            if (cfg.scheme_ != scheme || !http_authorities_equal(borrowed_text(std::string_view(cfg.authority_)), borrowed_text(authority), port_number(default_port))) {
                continue;
            }
            if (scheme != http_scheme::https || (preferred_tls_profile_id != 0 && cfg.tls_profile_id() == preferred_tls_profile_id)) {
                if (!exact_match || binding.order_ < exact_match->order_) {
                    exact_match.emplace(origin_pool_entry{binding.order_, binding.pool_});
                }
            } else if (!fallback_match || binding.order_ < fallback_match->order_) {
                fallback_match.emplace(origin_pool_entry{binding.order_, binding.pool_});
            }
        }
        if (exact_match) {
            return exact_match->pool_;
        }
        if (fallback_match) {
            return fallback_match->pool_;
        }
    }
    return {};
}

class http_client_state final : public std::enable_shared_from_this<http_client_state> {
public:
    http_client_state(event_loop loop, std::span<const http_client_config> configs, const http_client_worker_config& worker_config);

    http_client_state(const http_client_state&) = delete;
    http_client_state& operator=(const http_client_state&) = delete;

    void init_lifecycle() {
        lifecycle_.emplace(*this, loop_, client_phase::connected);
    }
    void request_stop() noexcept {
        if (lifecycle_) {
            lifecycle_->request_stop();
        }
    }
    [[nodiscard]] task<void> shutdown() {
        return lifecycle_->shutdown();
    }

    [[nodiscard]] http_client_ref ref();
    [[nodiscard]] http_client_ref ref(std::string_view alias);
    [[nodiscard]] task<void> upsert(const http_client_config& config, operation_options options) {
        lifecycle_->require_ready();
        return registry_.upsert(config, std::move(options));
    }
    [[nodiscard]] bool remove(std::string_view alias) {
        lifecycle_->require_ready();
        return registry_.remove(alias);
    }

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class client_lifecycle<http_client_state>;
    static constexpr std::string_view client_name{"HTTP"};
    [[noreturn]] static void throw_not_ready();
    [[nodiscard]] http_client_registry& backend() noexcept {
        return registry_;
    }

    event_loop loop_;
    worker_ref worker_;
    http_client_registry registry_;
    // Retires scopes before backend storage and its allocator are destroyed.
    std::optional<client_lifecycle<http_client_state>> lifecycle_;
};

http_client_state::http_client_state(event_loop loop, std::span<const http_client_config> configs, const http_client_worker_config& worker_config) :
    loop_(client_lifecycle<http_client_state>::require_loop(std::move(loop))),
    worker_(loop_.worker()),
    // Responses may outlive this client: the process resource backs them.
    registry_(asio_context(loop_), worker_, configs, make_http_client_worker_services(worker_config)) {}

void http_client_state::throw_not_ready() {
    throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client is closing", std::nullopt, nullptr, false);
}

http_client_ref http_client_state::ref() {
    lifecycle_->require_ready();
    return registry_.get_single_or_default(lifecycle_->operation_scope(), lifecycle_->token());
}

http_client_ref http_client_state::ref(std::string_view alias) {
    lifecycle_->require_ready();
    return registry_.get(alias, lifecycle_->operation_scope(), lifecycle_->token());
}
}  // namespace ruvia::detail

namespace ruvia {

http_client::http_client(event_loop loop, const http_client_config& config, const http_client_worker_config& worker) :
    http_client(std::move(loop), argument_list<http_client_config>(std::span<const http_client_config>(&config, 1)), worker) {}

http_client::http_client(event_loop loop, argument_list<http_client_config> configs, const http_client_worker_config& worker) :
    state_(std::make_shared<detail::http_client_state>(std::move(loop), configs.span(), worker)) {
    state_->init_lifecycle();
}

http_client::~http_client() {
    state_->request_stop();
}

http_client_ref http_client::ref() const& {
    return state_->ref();
}

http_client_ref http_client::ref(std::string_view alias) const& {
    return state_->ref(alias);
}

task<void> http_client::upsert(const http_client_config& config, operation_options options) & {
    return state_->upsert(config, std::move(options));
}

bool http_client::remove(std::string_view alias) & {
    return state_->remove(alias);
}

void http_client::request_stop() & noexcept {
    state_->request_stop();
}

task<void> http_client::shutdown() & {
    return state_->shutdown();
}

const worker_ref& http_client::worker() const& noexcept {
    return state_->worker();
}

}  // namespace ruvia
