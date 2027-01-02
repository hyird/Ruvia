#include "ruvia/http_client.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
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

#include <asio/io_context.hpp>

#include "client/client_lifecycle.h"
#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_pool.h"
#include "client/pool/http_client_registry.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/capability_scope.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "transport/tls/client_tls.h"
#include "transport/tls/tls.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::uint64_t origin_hash(http_scheme scheme, std::string_view host, std::uint16_t port) noexcept {
    auto hash = fnv1a_accumulate_byte(http_uri_host_hash(host), static_cast<unsigned char>(scheme));
    hash = fnv1a_accumulate_byte(hash, static_cast<unsigned char>(port >> 8));
    return fnv1a_accumulate_byte(hash, static_cast<unsigned char>(port));
}

}  // namespace

struct http_client_registry::origin_preparation final {
    origin_preparation(const http_client_config& source, stop_token owner_stop, stop_token user_stop) :
        alias_(source.alias_),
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
    initialize(definitions);
}

http_client_registry::http_client_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const http_client_config> configs, const http_client_worker_services& services) :
    io_context_(io_context),
    worker_(worker_value),
    services_(services),
    retirements_(worker_),
    preparations_(worker_) {
    initialize(configs);
}

template <typename config_type>
void http_client_registry::initialize(std::span<const config_type> configs) {
    aliases_.reserve(configs.size());
    std::size_t fixed = 0;
    for (const auto& config : configs) {
        validate_capability_alias(config.alias_, "HTTP client alias must not be empty");
        auto pool = std::make_shared<http_client_pool>(io_context_, worker_, startup_config(config), services_);
        if (pool->config().fixed_origin_) {
            ++fixed;
        }
        aliases_.push_back({std::string(std::string_view(config.alias_)), std::move(pool), next_origin_order_++});
    }
    std::ranges::sort(aliases_, {}, &alias_binding::alias_);
    if (std::ranges::adjacent_find(aliases_, {}, &alias_binding::alias_) != aliases_.end()) {
        throw std::invalid_argument("duplicate HTTP client alias");
    }
    origins_.reserve(fixed);
    for (std::size_t i = 0; i < aliases_.size(); ++i) {
        const auto& cfg = aliases_[i].pool_->config();
        if (cfg.fixed_origin_) {
            origins_.push_back({origin_hash(cfg.scheme_, cfg.uri_host_, cfg.port_), i});
        }
    }
    std::ranges::sort(origins_, {}, &origin_slot::hash_);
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
        throw std::system_error(make_error_code(http_client_errc::closing), "HTTP client registry is closing");
    }
}

task<void> http_client_registry::upsert(const http_client_config& config, operation_options options) {
    require_mutable();
    validate_capability_alias(config.alias_, "HTTP client alias must not be empty");
    auto input = std::make_unique<origin_preparation>(config, preparation_stop_.token(), options.stop_token_);
    return preparations_.attach(prepare_origin(std::move(input), std::move(options)));
}

void http_client_registry::require_prepared(stop_token stop, const operation_deadline& timeout) const {
    require_mutable();
    if (stop.stop_requested()) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "HTTP origin update cancelled");
    }
    if (timeout.expired()) {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP origin update deadline expired");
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
        } catch (const std::bad_alloc&) {
            throw;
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
    const auto index = static_cast<std::size_t>(position - aliases_.begin());
    const bool replacing = position != aliases_.end() && position->alias_ == alias;
    std::optional<origin_slot> next;
    if (const auto& cfg = replacement->config(); cfg.fixed_origin_) {
        next.emplace(origin_slot{origin_hash(cfg.scheme_, cfg.uri_host_, cfg.port_), index});
        // Prepare the only potentially throwing part of index publication.
        const auto count = origins_.size();
        if (count == origins_.capacity() && (!replacing || !position->pool_->config().fixed_origin_)) {
            if (count == origins_.max_size()) {
                throw std::length_error("HTTP client origin index is full");
            }
            origins_.reserve(count + (std::min)(count + 1, origins_.max_size() - count));
        }
    }
    if (replacing) {
        auto joining = position->pool_->join();
        retirements_.spawn(retire_origin(index, std::move(replacement), next, std::move(joining)));
        return;
    }
    if (next_origin_order_ == (std::numeric_limits<std::size_t>::max)()) {
        throw std::length_error("HTTP client origin registration order is exhausted");
    }
    const bool appending = position == aliases_.end();
    aliases_.insert(position, alias_binding{std::move(alias), std::move(replacement), next_origin_order_});
    ++next_origin_order_;
    if (!appending) {
        for (auto& slot : origins_) {
            if (slot.alias_index_ >= index) {
                ++slot.alias_index_;
            }
        }
    }
    if (next) {
        insert_origin(*next);
    }
}

bool http_client_registry::remove(std::string_view alias) {
    require_mutable();
    validate_capability_alias(alias, "HTTP client alias must not be empty");
    const auto position = std::ranges::lower_bound(aliases_, alias, std::less<>{}, &alias_binding::alias_);
    if (position == aliases_.end() || position->alias_ != alias) {
        return false;
    }
    const auto index = static_cast<std::size_t>(position - aliases_.begin());
    auto joining = position->pool_->join();
    retirements_.spawn(retire_origin(index, {}, std::nullopt, std::move(joining)));
    return true;
}

void http_client_registry::insert_origin(origin_slot slot) noexcept {
    const auto position = std::ranges::lower_bound(origins_, slot.hash_, {}, &origin_slot::hash_);
    origins_.insert(position, slot);
}

task<void> http_client_registry::retire_origin(std::size_t index, pool_owner_type replacement, std::optional<origin_slot> next, task<void> joining) {
    // task_group admits the child before starting it. Publish without allocating
    // or suspending, then let close callbacks observe the new bindings.
    auto retired = std::exchange(aliases_[index].pool_, std::move(replacement));
    if (retired->config().fixed_origin_) {
        const auto old = std::ranges::find(origins_, index, &origin_slot::alias_index_);
        if (!next || next->hash_ != old->hash_) {
            origins_.erase(old);
        } else {
            next.reset();
        }
    }
    if (next) {
        insert_origin(*next);
    }
    if (!aliases_[index].pool_) {
        aliases_.erase(aliases_.begin() + static_cast<std::ptrdiff_t>(index));
        if (index != aliases_.size()) {
            for (auto& slot : origins_) {
                if (slot.alias_index_ > index) {
                    --slot.alias_index_;
                }
            }
        }
    }
    retired->close_now();
    co_await std::move(joining);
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
            auto teardown = std::current_exception();
            if (!failure) {
                failure = std::move(teardown);
            } else if (!equivalent_failures(failure, teardown)) {
                report_unhandled_failure("HTTP client pool teardown", std::move(teardown));
            }
        }
    }
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

http_executor http_client_registry::bind(const alias_binding& binding, capability_scope& scope, stop_token host_stop) const {
    http_executor result(*binding.pool_, scope);
    result.pool_owner_ = binding.pool_;
    result.registry_ = this;
    result.host_stop_token_ = std::move(host_stop);
    return result;
}

http_executor http_client_registry::get_single_or_default(capability_scope& scope, stop_token host_stop) const {
    if (aliases_.size() != 1) {
        return get(default_capability_alias, scope, std::move(host_stop));
    }
    if (closing_) {
        throw std::system_error(make_error_code(http_client_errc::closing), "http client registry is closing");
    }
    return bind(aliases_.front(), scope, std::move(host_stop));
}

http_executor http_client_registry::get(std::string_view alias, capability_scope& scope, stop_token host_stop) const {
    if (closing_) {
        throw std::system_error(make_error_code(http_client_errc::closing), "http client registry is closing");
    }
    const auto found = std::ranges::lower_bound(aliases_, alias, std::less<>{}, &alias_binding::alias_);
    if (found == aliases_.end() || found->alias_ != alias) {
        throw std::system_error(make_error_code(http_client_errc::not_configured), "named HTTP client is not configured");
    }
    return bind(*found, scope, std::move(host_stop));
}

std::shared_ptr<http_client_pool> http_client_registry::find_origin(const http_client_resolved_redirect& target, std::uint64_t preferred_tls_profile_id) const {
    if (closing_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP client registry is closing", std::nullopt, nullptr, false);
    }
    const auto hash = origin_hash(target.scheme(), target.host(), target.port().value());
    const alias_binding* exact = nullptr;
    const alias_binding* fallback = nullptr;
    auto slot = std::ranges::lower_bound(origins_, hash, {}, &origin_slot::hash_);
    for (; slot != origins_.end() && slot->hash_ == hash; ++slot) {
        const auto& binding = aliases_[slot->alias_index_];
        const auto& cfg = binding.pool_->config();
        if (cfg.scheme_ != target.scheme() || cfg.port_ != target.port().value() || !http_uri_host_equals(cfg.uri_host_, target.host())) {
            continue;
        }
        auto*& match = cfg.tls_profile_id() == preferred_tls_profile_id ? exact : fallback;
        if (match == nullptr || binding.order_ < match->order_) {
            match = &binding;
        }
    }
    const auto* selected = exact != nullptr ? exact : fallback;
    return selected != nullptr ? selected->pool_ : nullptr;
}

class http_client_state final : public std::enable_shared_from_this<http_client_state> {
public:
    http_client_state(worker_ref worker, std::span<const http_client_config> configs, const http_client_worker_config& worker_config);

    http_client_state(const http_client_state&) = delete;
    http_client_state& operator=(const http_client_state&) = delete;

    void init_lifecycle() {
        lifecycle_.emplace(*this, worker_, client_phase::connected);
    }
    void request_stop() noexcept {
        if (lifecycle_) {
            lifecycle_->request_stop();
        }
    }
    [[nodiscard]] task<void> shutdown() {
        return lifecycle_->shutdown();
    }

    [[nodiscard]] http_executor executor();
    [[nodiscard]] http_executor executor(std::string_view alias);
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

    worker_ref worker_;
    http_client_registry registry_;
    // Retires scopes before backend storage and its allocator are destroyed.
    std::optional<client_lifecycle<http_client_state>> lifecycle_;
};

http_client_state::http_client_state(worker_ref worker, std::span<const http_client_config> configs, const http_client_worker_config& worker_config) :
    worker_(client_lifecycle<http_client_state>::require_worker(std::move(worker))),
    // Responses may outlive this client: the process resource backs them.
    registry_(asio_context(worker_), worker_, configs, make_http_client_worker_services(worker_config)) {}

void http_client_state::throw_not_ready() {
    throw std::system_error(make_error_code(http_client_errc::closing), "HTTP client is closing");
}

http_executor http_client_state::executor() {
    lifecycle_->require_ready();
    return registry_.get_single_or_default(lifecycle_->capability_scope(), lifecycle_->token());
}

http_executor http_client_state::executor(std::string_view alias) {
    lifecycle_->require_ready();
    return registry_.get(alias, lifecycle_->capability_scope(), lifecycle_->token());
}
}  // namespace ruvia::detail

namespace ruvia {

http_client::http_client(worker_ref worker_value, const http_client_config& config, const http_client_worker_config& worker) :
    http_client(std::move(worker_value), argument_list<http_client_config>(std::span<const http_client_config>(&config, 1)), worker) {}

http_client::http_client(worker_ref worker_value, argument_list<http_client_config> configs, const http_client_worker_config& worker) :
    state_(std::make_shared<detail::http_client_state>(std::move(worker_value), configs.span(), worker)) {
    state_->init_lifecycle();
}

http_client::~http_client() {
    state_->request_stop();
}

http_executor http_client::executor() const& {
    return state_->executor();
}

http_executor http_client::executor(std::string_view alias) const& {
    return state_->executor(alias);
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
