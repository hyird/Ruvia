#include "ruvia/asio_bridge.h"

#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <asio/execution_context.hpp>
#include <asio/io_context.hpp>

#include "cancellation/worker_stop_chain.h"
#include "event_loop/worker_loop_gate.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace detail {

class external_context_attachment_service;

struct attached_worker_state final : std::enable_shared_from_this<attached_worker_state> {
    attached_worker_state(asio::io_context& io_context, worker_queue_capacity queue_capacity, worker_blocking_pool_holder pool, move_only_function<void(std::exception_ptr) noexcept> failure);
    ~attached_worker_state();

    attached_worker_state(const attached_worker_state&) = delete;
    attached_worker_state& operator=(const attached_worker_state&) = delete;

    void attach(const std::shared_ptr<attached_worker_state>& self);
    void report_attached_failure(std::exception_ptr failure) noexcept;
    void shutdown_external_context() noexcept;

    worker_blocking_pool_holder blocking_pool_;
    external_context_attachment_service* service_{nullptr};
    bool claim_retained_{false};
    std::shared_ptr<worker_dispatcher> dispatcher_;
    worker_ref worker_;
    worker_stop_chain stop_;
    move_only_function<void(std::exception_ptr) noexcept> failure_;
    std::shared_ptr<worker_loop_gate> gate_;
};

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

    void retain(std::shared_ptr<attached_worker_state> state_value) noexcept {
        const std::lock_guard lock(mutex_);
        state_.swap(state_value);
    }

    void release_state(attached_worker_state* state_value) noexcept {
        std::shared_ptr<attached_worker_state> abandoned;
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
        std::shared_ptr<attached_worker_state> state;
        {
            const std::lock_guard lock(mutex_);
            state = std::move(state_);
            claimed_ = false;
        }
        if (state) {
            state->shutdown_external_context();
        }
    }

    std::mutex mutex_;
    bool claimed_{false};
    std::shared_ptr<attached_worker_state> state_;
};

asio::execution_context::id external_context_attachment_service::id;

attached_worker_state::attached_worker_state(asio::io_context& io_context, worker_queue_capacity queue_capacity, worker_blocking_pool_holder pool, move_only_function<void(std::exception_ptr) noexcept> failure) :
    blocking_pool_(std::move(pool)),
    service_(&asio::use_service<external_context_attachment_service>(io_context)),
    dispatcher_([&] {
        if (!service_->claim()) {
            throw std::invalid_argument("an io_context can have only one Ruvia worker attachment");
        }
        try {
            return std::make_shared<worker_dispatcher>(io_context, queue_capacity, observe_blocking_pool(blocking_pool_));
        } catch (...) {
            service_->release_claim();
            throw;
        }
    }()),
    worker_(worker_dispatcher::make_ref(dispatcher_)),
    stop_(*dispatcher_),
    failure_(std::move(failure)) {}

attached_worker_state::~attached_worker_state() {
    dispatcher_->detach_context();
    if (!claim_retained_ && service_ != nullptr) {
        service_->release_claim();
    }
}

void attached_worker_state::attach(const std::shared_ptr<attached_worker_state>& self) {
    const auto report_failure = [weak = weak_from_this()](std::exception_ptr failure) noexcept {
        if (const auto state = weak.lock()) {
            state->report_attached_failure(std::move(failure));
        } else {
            report_unhandled_failure("attached worker failure after retirement", std::move(failure));
        }
    };
    gate_ = std::make_shared<worker_loop_gate>(
        *dispatcher_,
        worker_,
        worker_loop_gate_hooks{
            .request_stop_ = [weak = weak_from_this()]() noexcept {
                if (const auto state = weak.lock()) {
                    state->stop_.request_stop(state->weak_from_this());
                }
            },
            .finalize_ = [weak = weak_from_this()]() noexcept {
                if (const auto state = weak.lock()) {
                    state->stop_.finalize(state->weak_from_this());
                }
            },
            .failure_sink_ = report_failure,
            .track_stop_listeners_ = true,
        });
    dispatcher_->bind_loop_gate(gate_);
    gate_->install_shutdown_registration();

    stop_.configure({
        .stop_admission_ = [this]() noexcept {
            gate_->complete_stop_admission();
        },
        .finalize_ = [this]() noexcept {
            dispatcher_->retire_context([this] {
                service_->release_state(this);
            });
        },
    });
    service_->retain(self);
    claim_retained_ = true;
    try {
        dispatcher_->enable_external_runner(report_failure);
    } catch (...) {
        service_->release_state(this);
        throw;
    }
}

void attached_worker_state::report_attached_failure(std::exception_ptr failure) noexcept {
    if (gate_) {
        gate_->stop();
    }
    if (!failure_) {
        report_unhandled_failure("attached worker failure", std::move(failure));
        return;
    }
    failure_(std::move(failure));
}

void attached_worker_state::shutdown_external_context() noexcept {
    stop_.abandon();
    dispatcher_->detach_context();
    dispatcher_->wait_for_reservations();
    const auto remaining = gate_ ? gate_->force_close_and_drain_unstarted() : std::size_t{0};
    if (remaining == 0) {
        return;
    }
    std::exception_ptr failure;
    try {
        failure = std::make_exception_ptr(std::logic_error("io_context destroyed while its attached worker still had root tasks, stop callbacks, or cleanup pending; keep running the context until the attachment retires"));
    } catch (...) {
        failure = std::current_exception();
    }
    report_unhandled_failure("attached worker", std::move(failure));
    std::terminate();
}

}  // namespace detail

asio::io_context& asio_context(const worker_ref& worker) {
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    if (dispatcher == nullptr) {
        throw std::logic_error("cannot access a default-constructed worker");
    }
    if (!dispatcher->attached()) {
        throw std::logic_error("worker execution context is detached");
    }
    return dispatcher->io_context();
}

worker_attachment::worker_attachment(asio::io_context& io_context, worker_attachment_options options) {
    const detail::worker_queue_capacity capacity(options.queue_capacity_);
    auto state_value = std::make_shared<detail::attached_worker_state>(io_context, capacity, detail::resolve_blocking_pool(options.blocking_pool_), std::move(options.failure_));
    state_value->attach(state_value);
    state_ = std::move(state_value);
}

worker_attachment::~worker_attachment() {
    request_stop();
}

bool worker_attachment::valid() const noexcept {
    return state_ != nullptr && state_->worker_.valid();
}

const worker_ref& worker_attachment::worker() const& noexcept {
    if (state_) {
        return state_->worker_;
    }
    static const worker_ref empty;
    return empty;
}

void worker_attachment::run() & {
    auto state_value = state_;
    if (!state_value) {
        throw std::logic_error("cannot run an invalid worker attachment");
    }
    if (!state_value->worker_.valid()) {
        throw std::logic_error("worker execution context is detached");
    }
    state_value->dispatcher_->run_context({}, {}, {});
}

void worker_attachment::request_stop() noexcept {
    if (state_ && state_->gate_) {
        state_->gate_->stop();
    }
}

worker_runner_guard::worker_runner_guard(const worker_attachment& attachment) :
    worker_runner_guard(attachment.state_ ? attachment.state_->dispatcher_ : nullptr) {}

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
