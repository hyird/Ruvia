#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

#include "file/static_root_publisher.h"
#include "host/app_state.h"
#include "host/runtime_control.h"
#include "host/web_worker_runtime.h"
#include "ruvia/app.h"
#include "ruvia/http_server.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "server/connection/worker_connections.h"
#include "server/listener/server_listener.h"
#include "server/listener/server_listener_backend.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

namespace ruvia::detail {

// The control frame owns app_state. This pin prevents run() from detaching
// its particular runtime while the control is queued or suspended.
class app_runtime_pin final {
public:
    explicit app_runtime_pin(app_state& state, const char* not_running_message = nullptr) :
        state_(state) {
        const std::lock_guard lock(state_.mutex_);
        if (not_running_message && !state_.lifecycle_.running()) {
            throw std::logic_error(not_running_message);
        }
        runtime_ = state_.runtime_.get();
        if (runtime_) {
            ++state_.runtime_controls_;
        }
    }
    ~app_runtime_pin() {
        if (runtime_) {
            const std::lock_guard lock(state_.mutex_);
            // A control can only unblock retirement, never the serving wait.
            if (--state_.runtime_controls_ == 0 && !state_.lifecycle_.running()) {
                state_.lifecycle_changed_.notify_one();
            }
        }
    }
    app_runtime_pin(const app_runtime_pin&) = delete;
    app_runtime_pin& operator=(const app_runtime_pin&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept {
        return runtime_ != nullptr;
    }
    [[nodiscard]] app_runtime_graph& runtime() const noexcept {
        return *runtime_;
    }
    [[nodiscard]] std::size_t worker_count() const noexcept {
        return runtime_->workers_.size();
    }
    [[nodiscard]] http_server_stats worker_stats(std::size_t index) const {
        return runtime_->workers_[index].runtime_->stats();
    }
    [[nodiscard]] worker_connections& connections(std::size_t index) const noexcept {
        return runtime_->workers_[index].runtime_->connections();
    }
    [[nodiscard]] bool post_worker_control(std::size_t index, move_only_function<void()> command) const noexcept {
        return runtime_->workers_[index].runtime_->runtime().post_control(std::move(command));
    }
    [[nodiscard]] const listener_control& controls() const noexcept {
        return runtime_->controls_;
    }
#if defined(_WIN32)
    [[nodiscard]] windows_acceptor& acceptor() const noexcept {
        return *runtime_->acceptor_;
    }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    [[nodiscard]] http3_worker_directory* http3_directory() const noexcept {
        return runtime_->http3_directory_.get();
    }
    void ensure_http3_directory(std::span<const listener_entry> entries) const {
        if (runtime_->http3_directory_ || std::ranges::none_of(entries, [](const auto& entry) {
            return entry.definition_.http3_.has_value();
        })) {
            return;
        }
        auto directory = std::make_unique<http3_worker_directory>(worker_count());
        for (std::size_t index = 0; index < worker_count(); ++index) {
            directory->bind_worker(index, runtime_->workers_[index].runtime_->runtime().worker());
        }
        runtime_->http3_directory_ = std::move(directory);
    }
#endif

private:
    app_state& state_;
    app_runtime_graph* runtime_;
};

owned_listen_configs app_state::own_listener_configs(listen_config_source source) {
    const auto owns_socket = [this](native_socket socket) noexcept {
        return owns_stopped_app_listener_socket(*this, socket);
    };
    return detail::own_listener_configs(mutex_, source, owns_socket);
}

http_server_stats app_state::stats() {
    // Stats may sample a published runtime during startup and shutdown.
    const app_runtime_pin pin(*this);
    if (!pin) {
        return {};
    }
    auto total = server_listener_backend::aggregate_stats(pin);
    if (pin.runtime().static_root_) {
        total.static_root_refresh_failures_ = pin.runtime().static_root_->failures();
    }
    return total;
}

app_runtime_pin app_state::pin_running_runtime(const char* message) {
    return app_runtime_pin(*this, message);
}

bool app_state::backend_running() const {
    const std::lock_guard lock(mutex_);
    return lifecycle_.running();
}

listener_run app_state::listener_settings(const app_runtime_pin& pin) const noexcept {
    return {
        .validation_ = {.worker_count_ = pin.worker_count(), .connection_ = static_cast<bool>(config_.options_.connection_), .request_stream_ = static_cast<bool>(config_.options_.request_stream_)},
        .key_origin_ = pin.runtime().tls_key_origin_,
        .observe_client_hello_ = static_cast<bool>(config_.options_.tls_client_hello_),
        .configuration_ = config_.configuration_,
        .active_plan_ = pin.runtime().route_plan_,
        .static_root_ = pin.runtime().static_root_,
    };
}

}  // namespace ruvia::detail

template class ruvia::listener_controls<ruvia::application>;
