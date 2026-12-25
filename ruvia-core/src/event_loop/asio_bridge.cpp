#include "ruvia/asio_bridge.h"

#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <asio/execution_context.hpp>
#include <asio/io_context.hpp>

#include "event_loop/event_loop_state.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/move_only_function.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace detail {

class external_context_attachment_service final : public asio::execution_context::service {
public:
    static asio::execution_context::id id;

    explicit external_context_attachment_service(asio::execution_context& context_value) :
        asio::execution_context::service(context_value) {}

    [[nodiscard]] bool claim() noexcept {
        const std::lock_guard lock(mutex_);
        if (claimed_) {
            return false;
        }
        claimed_ = true;
        return true;
    }

    void release_claim() noexcept {
        const std::lock_guard lock(mutex_);
        claimed_ = false;
    }

    void retain(std::shared_ptr<event_loop_state> state_value) noexcept {
        {
            const std::lock_guard lock(mutex_);
            state_.swap(state_value);
        }
    }

    void release_state(event_loop_state* state_value) noexcept {
        std::shared_ptr<event_loop_state> abandoned;
        {
            const std::lock_guard lock(mutex_);
            if (state_.get() != state_value) {
                return;
            }
            abandoned = std::move(state_);
            claimed_ = false;
        }
    }

private:
    void shutdown() override {
        std::shared_ptr<event_loop_state> state;
        {
            const std::lock_guard lock(mutex_);
            state = std::move(state_);
            claimed_ = false;
        }
        if (state) {
            // The context is entering Asio's service shutdown, so no new handler
            // may be queued here. Retire the worker before the context destroys
            // its scheduler. The state may still be held by event_loop_ref/Attachment;
            // those handles become terminal and no longer expose a dangling
            // io_context reference.
            state->shutdown_external_context();
        }
    }

    std::mutex mutex_;
    bool claimed_{false};
    std::shared_ptr<event_loop_state> state_;
};

asio::execution_context::id external_context_attachment_service::id;

external_context_claim::external_context_claim(asio::io_context& io_context) :
    service_(&asio::use_service<external_context_attachment_service>(io_context)) {
    if (!service_->claim()) {
        throw std::invalid_argument("an io_context can have only one Ruvia event loop attachment");
    }
}

external_context_claim::~external_context_claim() {
    if (!retained_) {
        service_->release_claim();
    }
}

void external_context_claim::retain(std::shared_ptr<event_loop_state> state_value) noexcept {
    service_->retain(std::move(state_value));
    retained_ = true;
}

void external_context_claim::release(event_loop_state* state_value) noexcept {
    service_->release_state(state_value);
}

attached_context::attached_context(asio::io_context& io_context, worker_queue_capacity queue_capacity, blocking_pool* pool, move_only_function<void(std::exception_ptr) noexcept> failure) :
    claim_(io_context),
    dispatcher_(std::make_shared<worker_dispatcher>(io_context, queue_capacity, pool)),
    worker_(worker_dispatcher::make_ref(dispatcher_)),
    stop_(*dispatcher_),
    failure_(std::move(failure)) {}

attached_context::~attached_context() {
    dispatcher_->detach_context();
}

struct event_loop_access final {
    static detail::event_loop_state& require_attached(const event_loop_ref& loop) {
        if (!loop.state_) {
            throw std::logic_error("cannot access a default-constructed event loop");
        }
        if (!loop.state_->worker_.valid()) {
            throw std::logic_error("event loop execution context is detached");
        }
        return *loop.state_;
    }
};

}  // namespace detail

asio::io_context& asio_context(const event_loop_ref& loop) {
    return detail::event_loop_access::require_attached(loop).io_context_;
}

asio::io_context::executor_type asio_executor(const event_loop_ref& loop) {
    return detail::event_loop_access::require_attached(loop).executor_;
}

event_loop_attachment::event_loop_attachment(asio::io_context& io_context, event_loop_attachment_options options) {
    const detail::worker_queue_capacity capacity(options.queue_capacity_);
    auto state_value = std::make_shared<detail::event_loop_state>(io_context, capacity, detail::resolve_blocking_pool(options.blocking_pool_), std::move(options.failure_));
    state_value->install_shutdown_registration();
    state_value->attach(state_value);
    state_ = std::move(state_value);
}

event_loop_attachment::~event_loop_attachment() {
    request_stop();
}

bool event_loop_attachment::valid() const noexcept {
    return state_ != nullptr && state_->worker_.valid();
}

event_loop_ref event_loop_attachment::loop() const& noexcept {
    return event_loop_ref(state_);
}

void event_loop_attachment::run() & {
    auto state_value = state_;
    if (!state_value) {
        throw std::logic_error("cannot run an invalid event loop attachment");
    }
    if (!state_value->worker_.valid()) {
        throw std::logic_error("event loop execution context is detached");
    }
    state_value->dispatcher_.run_context({}, {}, {});
}

void event_loop_attachment::request_stop() noexcept {
    if (state_) {
        state_->stop();
    }
}

event_loop_runner_guard::event_loop_runner_guard(const event_loop_attachment& attachment) :
    event_loop_runner_guard(attachment.state_) {}

event_loop_runner_guard::event_loop_runner_guard(const event_loop_ref& loop) :
    event_loop_runner_guard(loop.state_) {}

event_loop_runner_guard::event_loop_runner_guard(std::shared_ptr<detail::event_loop_state> state) :
    state_(std::move(state)) {
    if (!state_) {
        throw std::logic_error("cannot guard a default-constructed event loop");
    }
    if (!state_->worker_.valid()) {
        throw std::logic_error("event loop execution context is detached");
    }
    previous_ = state_->dispatcher_.enter_worker();
}

event_loop_runner_guard::~event_loop_runner_guard() {
    state_->dispatcher_.leave_worker(previous_);
}

}  // namespace ruvia
