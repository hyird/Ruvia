#include "ruvia/app.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/ssl.h>

#include "file/static_root_publisher.h"
#include "host/app_state.h"
#include "host/config_validation.h"
#include "host/locked_vector_ops.h"
#include "host/runtime_control.h"
#include "host/web_worker_runtime.h"
#include "routing/route_table.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_connection.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"
#include "server/server_options.h"
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

namespace ruvia::detail {

std::size_t default_application_worker_count() noexcept {
    return (std::max)(1U, std::thread::hardware_concurrency());
}

namespace {

// Validates the whole aggregate before publishing any of it.
void set_worker_config(application_config& settings, const application_worker_config& config) {
    ensure_positive_size(config.worker_count_, "worker count must be greater than zero");
    if (config.process_signal_handlers_ != process_signal_handler_policy::external_owner && config.process_signal_handlers_ != process_signal_handler_policy::install) {
        throw std::invalid_argument("process signal handler policy is invalid");
    }
    const worker_queue_capacity capacity(config.worker_queue_capacity_);
    settings.options_.worker_count_ = config.worker_count_;
    settings.options_.worker_queue_capacity_ = capacity.value();
    settings.process_signal_handlers_ = config.process_signal_handlers_;
}

}  // namespace

app_state::app_state() {
    // Register OpenSSL cleanup before activation takes custody of credentials.
    if (OPENSSL_init_ssl(0, nullptr) != 1) {
        throw std::runtime_error("failed to initialize OpenSSL");
    }
    set_worker_config(config_, application_worker_config{});
}

app_state::~app_state() = default;

}  // namespace ruvia::detail

namespace ruvia {

application& application::instance() {
    static application singleton;
    return singleton;
}

application::application() :
    listener_controls(nullptr) {}

// Constructed only on the first app() call, never by a static controller.
// Destruction runs before OpenSSL cleanup even when discovery preceded main.
struct application::activation final {
    explicit activation(application& owner) :
        owner_(owner) {
        auto state = std::make_shared<detail::app_state>();
        owner_.backend_ = detail::make_app_listener_backend(state);
        owner_.state_ = std::move(state);
    }

    ~activation() {
        owner_.backend_.reset();
        owner_.state_.reset();
    }

    application& owner_;
};

application& app() {
    static const application::activation active(application::instance());
    return active.owner_;
}

application::~application() = default;

const env& application::env() const& noexcept {
    return state_->config_.env_;
}

application& application::set_env(ruvia::env environment) & {
    ruvia::env retired = std::move(environment);
    return detail::mutate_stopped_app(*this, *state_, "cannot change env while app is running", [&retired](detail::application_config& configuration) {
        std::swap(configuration.env_, retired);
    });
}

blocking_pool_stats application::blocking_pool_stats() const {
    auto& state_value = *state_;
    std::lock_guard lock(state_value.mutex_);
    if (!state_value.runtime_ || !state_value.runtime_->blocking_pool_) {
        return {};
    }
    return state_value.runtime_->blocking_pool_->stats();
}

std::vector<web_worker_ref> application::worker_refs() const {
    auto& state_value = *state_;
    std::vector<web_worker_ref> result;
    for (;;) {
        std::size_t expected = 0;
        {
            std::lock_guard lock(state_value.mutex_);
            if (!state_value.runtime_ || !state_value.runtime_->workers_ready_) {
                return {};
            }
            if (result.capacity() >= state_value.runtime_->workers_.size()) {
                for (const auto& worker : state_value.runtime_->workers_) {
                    result.push_back(worker.runtime_->web_worker());
                }
                return result;
            }
            expected = state_value.runtime_->workers_.size();
        }
        result.reserve(expected);
    }
}

web_worker_ref application::worker_for(std::uint64_t key) const {
    auto& state_value = *state_;
    std::lock_guard lock(state_value.mutex_);
    if (!state_value.runtime_ || !state_value.runtime_->workers_ready_ || state_value.runtime_->workers_.empty()) {
        return {};
    }
    return state_value.runtime_->workers_[key % state_value.runtime_->workers_.size()].runtime_->web_worker();
}

web_worker_ref application::worker_for(std::string_view key) const {
    return worker_for(ruvia::worker_selection_hash(key));
}

void application::request_stop() & noexcept {
    auto& state_value = *state_;
    detail::app_runtime_graph* rollback = nullptr;
    {
        std::lock_guard lock(state_value.mutex_);
        const auto request = state_value.lifecycle_.request_stop();
        if (request == detail::app_stop_request::ignored) {
            return;
        }
        // A serving app's run() owner wakes below and stops admission, then
        // the runtime, which closes every connection at once. A startup stop
        // rolls back a published runtime here instead; the control count pins
        // it against retirement while its stop callbacks run outside the lock,
        // where they may reenter the application.
        if (request == detail::app_stop_request::startup && state_value.runtime_ != nullptr) {
            rollback = state_value.runtime_.get();
            ++state_value.runtime_controls_;
        }
    }
    if (rollback != nullptr) {
        detail::request_runtime_stop(*rollback);
        // Notify before unlocking: the woken run() owner retires the runtime
        // and may return, ending the application, as soon as the lock frees.
        std::lock_guard lock(state_value.mutex_);
        --state_value.runtime_controls_;
        state_value.lifecycle_changed_.notify_all();
        return;
    }
    state_value.lifecycle_changed_.notify_all();
}

}  // namespace ruvia

namespace ruvia {

namespace {

using app_hook_vector_member = std::vector<detail::callback_registration<app_hook>> detail::application_config::*;

application& append_app_hook_stopped(application& app, detail::app_state& state_value, app_hook_vector_member member, app_hook hook, const char* running_message, const char* null_message) {
    {
        std::lock_guard lock(state_value.mutex_);
        detail::ensure_app_not_running(state_value.lifecycle_.active(), running_message);
    }
    auto owned = detail::own_callback(std::move(hook));
    if (!owned) {
        throw std::invalid_argument(null_message);
    }
    const auto ensure_stopped = [&state_value, running_message] {
        detail::ensure_app_not_running(state_value.lifecycle_.active(), running_message);
    };
    detail::with_locked_vector_capacity(
        state_value.mutex_, state_value.config_.*member,
        [&]() -> std::size_t {
        ensure_stopped();
        auto& hooks = state_value.config_.*member;
        if (hooks.size() < hooks.capacity()) {
            hooks.push_back(std::move(owned));
            return 0;
        }
        return detail::locked_vector_growth_capacity(hooks.capacity());
    },
        ensure_stopped);
    return app;
}

}  // namespace

application& application::set_static_root(static_root_publisher_config config) & {
    require_stopped("cannot change document root while app is running");
    detail::document_root_config_storage replacement(std::move(config));
    std::optional<detail::document_root_config_storage> retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot change document root while app is running", [&replacement, &retired](detail::application_config& configuration) {
        retired = std::exchange(configuration.document_root_config_, std::move(replacement));
    });
}

application& application::clear_static_root() & {
    std::optional<detail::document_root_config_storage> retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot change document root while app is running", [&retired](detail::application_config& configuration) {
        retired = std::exchange(configuration.document_root_config_, std::nullopt);
    });
}

// Every dispatch_configuration member funnels through this guard.
void application::edit_configuration(function_ref<void(detail::app_configuration&)> edit) {
    auto& state_value = *state_;
    std::lock_guard lock(state_value.mutex_);
    detail::ensure_app_not_running(state_value.lifecycle_.active(), "cannot change dispatch configuration while app is running");
    edit(state_value.config_.configuration_);
}

application& application::set_blocking_pool(blocking_pool_options config) & {
    return detail::mutate_stopped_app(*this, *state_, "cannot change the blocking pool while app is running", [&config](detail::application_config& configuration) {
        configuration.blocking_pool_ = detail::resolve_blocking_pool_options(config);
    });
}

application& application::disable_blocking_pool() & {
    return detail::mutate_stopped_app(*this, *state_, "cannot change the blocking pool while app is running", [](detail::application_config& configuration) {
        configuration.blocking_pool_.reset();
    });
}

application& application::load_dotenv(dotenv_options options) & {
    auto& state_value = *state_;
    auto ensure_stopped = [&state_value] {
        detail::ensure_app_not_running(state_value.lifecycle_.active(), "cannot load dotenv while app is running");
    };
    detail::load_dotenv_unlocked(state_value.mutex_, state_value.config_.env_, nullptr, options, ensure_stopped);
    return *this;
}

application& application::load_dotenv(const std::filesystem::path& path, dotenv_options options) & {
    auto& state_value = *state_;
    auto ensure_stopped = [&state_value] {
        detail::ensure_app_not_running(state_value.lifecycle_.active(), "cannot load dotenv while app is running");
    };
    detail::load_dotenv_unlocked(state_value.mutex_, state_value.config_.env_, &path, options, ensure_stopped);
    return *this;
}

application& application::apply_routes(route_configurator configure) & {
    require_stopped("cannot register routes while app is running");
    if (!configure) {
        throw std::invalid_argument("route configurator must not be empty");
    }
    detail::route_collection staged;
    auto builder = detail::routes_access::make(staged);
    configure(builder);
    return detail::mutate_stopped_app(*this, *state_, "cannot register routes while app is running", [&staged](detail::application_config& configuration) {
        configuration.routes_.merge_from(std::move(staged));
    });
}

application& application::clear_routes() & {
    detail::route_collection retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot clear routes while app is running", [&retired](detail::application_config& configuration) {
        retired = std::move(configuration.routes_);
        configuration.routes_.clear();
    });
}

application& application::set_workers(application_worker_config config) & {
    return detail::mutate_stopped_app(*this, *state_, "cannot change worker config while app is running", [&config](detail::application_config& configuration) {
        detail::set_worker_config(configuration, config);
    });
}

application& application::set_server_config(server_config config) & {
    require_stopped("cannot change server config while app is running");
    detail::http_server_options validated;
    validated.set_server(std::move(config));
    // Old values retire with validated, after the app mutex is released.
    return detail::mutate_stopped_app(*this, *state_, "cannot change server config while app is running", [&validated](detail::application_config& configuration) {
        std::swap(configuration.options_.server_, validated.server_);
    });
}

application& application::add_start_hook(app_hook hook) & {
    return append_app_hook_stopped(*this, *state_, &detail::application_config::on_start_hooks_, std::move(hook), "cannot register on_start hook while app is running", "on_start hook must not be null");
}

application& application::clear_start_hooks() & {
    return detail::mutate_stopped_app(*this, *state_, "cannot register on_start hook while app is running", [retired = std::vector<detail::callback_registration<app_hook>>{}](detail::application_config& configuration) mutable {
        // The cleared targets retire with this lambda, after the app lock.
        retired.swap(configuration.on_start_hooks_);
    });
}

application& application::add_stop_hook(app_hook hook) & {
    return append_app_hook_stopped(*this, *state_, &detail::application_config::on_stop_hooks_, std::move(hook), "cannot register on_stop hook while app is running", "on_stop hook must not be null");
}

application& application::clear_stop_hooks() & {
    return detail::mutate_stopped_app(*this, *state_, "cannot register on_stop hook while app is running", [retired = std::vector<detail::callback_registration<app_hook>>{}](detail::application_config& configuration) mutable {
        retired.swap(configuration.on_stop_hooks_);
    });
}

application& application::add_background_task(app_background_task task_value) & {
    auto& state_value = *state_;
    {
        std::lock_guard lock(state_value.mutex_);
        detail::ensure_app_not_running(state_value.lifecycle_.active(), "cannot register background task while app is running");
    }
    auto owned = detail::own_callback(std::move(task_value));
    if (!owned) {
        throw std::invalid_argument("background task must not be null");
    }
    const auto ensure_stopped = [&state_value] {
        detail::ensure_app_not_running(state_value.lifecycle_.active(), "cannot register background task while app is running");
    };
    detail::with_locked_vector_capacity(
        state_value.mutex_, state_value.config_.background_tasks_,
        [&]() -> std::size_t {
        ensure_stopped();
        auto& tasks = state_value.config_.background_tasks_;
        if (tasks.size() < tasks.capacity()) {
            tasks.push_back(std::move(owned));
            return 0;
        }
        return detail::locked_vector_growth_capacity(tasks.capacity());
    },
        ensure_stopped);
    return *this;
}

application& application::clear_background_tasks() & {
    return detail::mutate_stopped_app(*this, *state_, "cannot register background task while app is running", [retired = std::vector<detail::callback_registration<app_background_task>>{}](detail::application_config& configuration) mutable {
        retired.swap(configuration.background_tasks_);
    });
}

application& application::set_trusted_proxies(trusted_proxy_config config) & {
    require_stopped("cannot change trusted proxies while app is running");
    detail::http_server_options validated;
    validated.set_trusted_proxies(config);
    http_client_ip_extractor retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot change trusted proxies while app is running", [&validated, &retired](detail::application_config& configuration) {
        retired = std::exchange(configuration.options_.trusted_proxies_, std::move(validated.trusted_proxies_));
    });
}

application& application::clear_trusted_proxies() & {
    http_client_ip_extractor retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot change trusted proxies while app is running", [&retired](detail::application_config& configuration) {
        retired = std::exchange(configuration.options_.trusted_proxies_, http_client_ip_extractor{});
    });
}

application& application::set_callbacks(http_server_callbacks callbacks) & {
    // Built outside the lock; the swapped-out set retires with this lambda,
    // after the app lock, so a target's destructor may reenter the app.
    return detail::mutate_stopped_app(*this, *state_, "cannot change host callbacks while app is running", [replacement = std::make_unique<http_server_callbacks>(std::move(callbacks))](detail::application_config& configuration) mutable {
        std::swap(configuration.callbacks_, replacement);
        configuration.options_.use_callbacks(*configuration.callbacks_);
    });
}

void application::require_stopped(const char* running_message) const {
    std::lock_guard lock(state_->mutex_);
    detail::ensure_app_not_running(state_->lifecycle_.active(), running_message);
}

worker_capability_catalog application::capabilities() const {
    std::lock_guard lock(state_->mutex_);
    detail::ensure_app_not_running(state_->lifecycle_.active(), "cannot configure capability while app is running");
    return state_->config_.capability_extensions_;
}

bool application::try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) & {
    std::lock_guard lock(state_->mutex_);
    detail::ensure_app_not_running(state_->lifecycle_.active(), "cannot configure capability while app is running");
    return state_->config_.capability_extensions_.try_swap(expected, replacement);
}

}  // namespace ruvia
