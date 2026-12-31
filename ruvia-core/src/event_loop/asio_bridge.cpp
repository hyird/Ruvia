#include "ruvia/asio_bridge.h"

#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <variant>

#include <asio/execution_context.hpp>
#include <asio/io_context.hpp>

#include "event_loop/worker_loop_gate.h"
#include "ruvia/detail/worker_capacity.h"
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

    void retain(std::shared_ptr<worker_loop_gate> gate_value) noexcept {
        const std::lock_guard lock(mutex_);
        gate_.swap(gate_value);
    }

    void release_state(worker_loop_gate* gate_value) noexcept {
        std::shared_ptr<worker_loop_gate> abandoned;
        {
            const std::lock_guard lock(mutex_);
            if (gate_.get() != gate_value) {
                return;
            }
            abandoned = std::move(gate_);
            claimed_ = false;
        }
    }

private:
    void shutdown() override {
        std::shared_ptr<worker_loop_gate> gate;
        {
            const std::lock_guard lock(mutex_);
            gate = std::move(gate_);
            claimed_ = false;
        }
        if (gate) {
            gate->shutdown_external_context();
        }
    }

    std::mutex mutex_;
    bool claimed_{false};
    std::shared_ptr<worker_loop_gate> gate_;
};

asio::execution_context::id external_context_attachment_service::id;

external_context_claim::external_context_claim(asio::io_context& io_context) :
    service_(&asio::use_service<external_context_attachment_service>(io_context)) {
    if (!service_->claim()) {
        throw std::invalid_argument("an io_context can have only one Ruvia worker attachment");
    }
}

external_context_claim::~external_context_claim() {
    if (!retained_) {
        service_->release_claim();
    }
}

void external_context_claim::retain(std::shared_ptr<worker_loop_gate> gate_value) noexcept {
    service_->retain(std::move(gate_value));
    retained_ = true;
}

void external_context_claim::release(worker_loop_gate* gate_value) noexcept {
    service_->release_state(gate_value);
}

attached_context::attached_context(asio::io_context& io_context, worker_queue_capacity queue_capacity, worker_attachment_options&& options) :
    claim_(io_context),
    blocking_pool_(resolve_blocking_pool(options.blocking_pool_)),
    dispatcher_(std::make_shared<worker_dispatcher>(io_context, queue_capacity, observe_blocking_pool(blocking_pool_))),
    failure_(std::move(options.failure_)) {}

attached_context::~attached_context() {
    dispatcher_->detach_context();
}

worker_loop_gate::worker_loop_gate(asio::io_context& external_context, worker_queue_capacity capacity, worker_attachment_options&& options) :
    context_ownership_(std::in_place_type<attached_context>, external_context, capacity, std::move(options)),
    worker_(worker_dispatcher::make_ref(std::get<attached_context>(context_ownership_).dispatcher_)),
    dispatcher_(*worker_dispatcher::of(worker_)),
    work_(external_context.get_executor()) {}

}  // namespace detail

asio::io_context& asio_context(const worker_ref& worker) {
    return asio_executor(worker).context();
}

worker_attachment::worker_attachment(asio::io_context& io_context, worker_attachment_options options) {
    const detail::worker_queue_capacity capacity(options.queue_capacity_);
    gate_ = std::make_shared<detail::worker_loop_gate>(io_context, capacity, std::move(options));
    gate_->attach();
}

worker_attachment::~worker_attachment() {
    request_stop();
}

bool worker_attachment::valid() const noexcept {
    return gate_ != nullptr && gate_->worker().valid();
}

const worker_ref& worker_attachment::worker() const& noexcept {
    if (gate_) {
        return gate_->worker();
    }
    static const worker_ref empty;
    return empty;
}

void worker_attachment::run() & {
    auto gate_value = gate_;
    if (!gate_value) {
        throw std::logic_error("cannot run an invalid worker attachment");
    }
    if (!gate_value->worker().valid()) {
        throw std::logic_error("worker execution context is detached");
    }
    gate_value->dispatcher().run_context({}, {}, {});
}

void worker_attachment::request_stop() noexcept {
    if (gate_) {
        gate_->dispatcher().close();
    }
}

worker_runner_guard::worker_runner_guard(const worker_attachment& attachment) :
    worker_runner_guard(attachment.gate_ ? attachment.gate_->dispatcher().shared_from_this() : nullptr) {}

worker_runner_guard::worker_runner_guard(const worker_ref& worker) :
    worker_runner_guard(worker.dispatcher_) {}

worker_runner_guard::worker_runner_guard(std::shared_ptr<detail::worker_dispatcher> dispatcher) :
    dispatcher_(std::move(dispatcher)) {
    if (!dispatcher_) {
        throw std::logic_error("cannot guard a default-constructed worker");
    }
    if (!dispatcher_->attached()) {
        throw std::logic_error("worker execution context is detached");
    }
    previous_ = dispatcher_->enter_worker();
}

worker_runner_guard::~worker_runner_guard() {
    dispatcher_->leave_worker(previous_);
}

}  // namespace ruvia
