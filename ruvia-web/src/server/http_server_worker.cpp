#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <asio/bind_executor.hpp>

#include "host/locked_vector_ops.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/task.h"
#include "server/http_server_internal.h"

namespace ruvia::detail {
namespace {

http_server_options standalone_options(const server_config& config, std::size_t count) {
    http_server_options options;
    options.set_server(config);
    options.worker_count_ = count;
    return options;
}

[[nodiscard]] const compiled_route_plan& empty_standalone_route_plan() noexcept {
    static const compiled_route_plan plan;
    return plan;
}

}  // namespace

http_server_state::http_server_state(worker_ref worker, const server_config& config, std::size_t index, std::size_t count
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    std::shared_ptr<http3_worker_directory> directory
#endif
    ) :
    worker_(require_worker(std::move(worker))),
    options_(standalone_options(config, count)),
    inbound_budget_(options_.server_.max_inbound_buffer_bytes_per_worker_),
    tasks_(worker_),
    routes_(route_table::make_unbound(empty_standalone_route_plan())),
    capabilities_(worker_, {}, options_, *routes_),
    connections_(asio_context(worker_), worker_, *routes_, capabilities_, options_, token_, phase_, tasks_, {}, {.target_ = this, .invoke_ = &fail}, index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        {.directory_ = directory.get(), .worker_index_ = index}
#endif
        ),
    changed_(worker_) {
    options_.inbound_budget_ = &inbound_budget_;
    options_.codecs_ = &codecs_;
    closed_waiters_.reserve(2);
#if defined(RUVIA_ENABLE_HTTP3)
    directory_ = std::move(directory);
#endif
}

http_server_state::~http_server_state() {
    if (failure_ && !failure_observed_) {
        report_unhandled_failure("HTTP server", failure_);
    }
}

void http_server_state::bind_stop() {
    auto registration = worker_.on_stop([weak = weak_from_this()] {
        return close_on_loop_stop(weak);
    });
    {
        std::lock_guard lock(closed_mutex_);
        if (!closed_) {
            std::swap(stop_registration_, registration);
        }
    }
}

void http_server_state::adopt(const listener_endpoint& endpoint, native_socket socket, adopt_options options) {
    try {
        require_current();
        if (!mark_worker_touched()) {
            throw std::logic_error("HTTP server is closing");
        }
        require_running();
    } catch (...) {
        close_native_socket(socket);
        throw;
    }
    connections_.adopt_connection(endpoint, socket, options);
}

bool http_server_state::mark_worker_touched() noexcept {
    auto expected = close_gate::untouched;
    if (close_gate_.compare_exchange_strong(expected, close_gate::touched, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return true;
    }
    return expected == close_gate::touched;
}

http_server_stats http_server_state::stats() const {
    auto result = connections_.stats();
    result.worker_failures_ = fatal_count_.load(std::memory_order_relaxed);
    return result;
}

worker_ref http_server_state::require_worker(worker_ref worker) {
    if (!worker.valid()) {
        throw std::invalid_argument("HTTP server requires a valid event loop");
    }
    return worker;
}

void http_server_state::require_current() const {
    if (!worker_.is_current()) {
        throw std::logic_error("HTTP server operation must run on its bound event loop");
    }
}

void http_server_state::require_open() const {
    if (closing_.load(std::memory_order_acquire)) {
        throw std::logic_error("HTTP server is closing");
    }
}

void http_server_state::require_running() const {
    require_open();
    if (!started_ || starting_) {
        throw std::logic_error("HTTP server is not started");
    }
}

void http_server_state::fail(void* target, const std::exception_ptr& error) noexcept {
    auto& self = *static_cast<http_server_state*>(target);
    {
        std::lock_guard lock(self.failure_mutex_);
        if (!self.failure_) {
            self.failure_ = error;
        }
    }
    self.fatal_count_.fetch_add(1, std::memory_order_relaxed);
    fail_server_group(self.group_, error);
}

document_root_binding http_server_state::bind_document_root() {
    if (!document_root_) {
        return document_root_binding::none();
    }
    if (!retired_document_roots_.empty()) {
        std::erase_if(retired_document_roots_, [](const std::unique_ptr<document_root_generation>& generation) {
            return !generation->leased();
        });
    }
    const auto latest = document_root_->generation();
    if (current_document_root_ == nullptr || latest != adopted_document_root_generation_) {
        auto next = std::make_unique<document_root_generation>(document_root_->snapshot());
        if (current_document_root_ != nullptr && current_document_root_->leased()) {
            retired_document_roots_.push_back(std::move(current_document_root_));
        }
        current_document_root_ = std::move(next);
        adopted_document_root_generation_ = latest;
    }
    return document_root_binding::configured(*current_document_root_);
}

document_root_binding http_server_state::bind_document_root_thunk(void* target) {
    return static_cast<http_server_state*>(target)->bind_document_root();
}

task<void> http_server_state::prepare_start_owned(std::shared_ptr<http_server_state> self, std::span<const listener_entry> entries, http_server_listener_sessions prepared, worker_start_payload payload) {
    self->require_current();
    (void)self->mark_worker_touched();
    self->require_open();
    if (self->started_ || self->starting_) {
        throw std::logic_error("HTTP server can only start once");
    }
    self->starting_ = true;
    activity active(*self);
    self->phase_ = http_server_worker_state::running;
    std::exception_ptr failure;
    try {
        self->options_.env_ = payload.env_;
        self->options_.rate_limit_ = payload.rate_limit_;
        if (payload.document_root_) {
            self->document_root_ = std::move(payload.document_root_);
            self->adopted_document_root_generation_ = self->document_root_->generation();
            self->current_document_root_ = std::make_unique<document_root_generation>(self->document_root_->snapshot());
            self->options_.document_root_.bind_standalone(self.get(), &bind_document_root_thunk);
        }
        if (payload.route_plan_) {
            self->route_plan_ = std::move(payload.route_plan_);
            self->controllers_ = controller_store(*self->route_plan_, payload.multi_worker_);
            self->routes_->bind(*self->route_plan_, self->controllers_);
        }
        self->capabilities_.configure(std::move(payload.capabilities_), self->options_, *self->routes_);
        self->connections_.prepare();
        self->connections_.prepare_listeners(entries, std::move(prepared)
#if defined(RUVIA_ENABLE_HTTP3)
                                                          ,
            self->directory_.get()
#endif
        );
        co_await self->capabilities_.start();
        if (!self->token_.stop_requested() && self->capabilities_.has_live_peer_dependencies()) {
            self->capabilities_.activate_retained_io();
        }
        self->require_open();
    } catch (...) {
        failure = std::current_exception();
    }
    self->starting_ = false;
    self->changed_.notify();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

task<void> http_server_state::close_on_loop_stop(std::weak_ptr<http_server_state> owner) {
    if (auto state = owner.lock()) {
        state->require_current();
        close_server_group(state->group_);
        runtime_control_completion completion(state->worker_);
        state->subscribe_closed(completion.make_receipt());
        co_await completion.wait();
        (void)completion.failure();
    }
}

void http_server_state::finish_closed() noexcept {
    std::vector<runtime_control_completion::receipt> waiters;
    worker_stop_registration registration;
    {
        std::lock_guard lock(closed_mutex_);
        closed_ = true;
        std::swap(stop_registration_, registration);
        waiters.swap(closed_waiters_);
    }
    registration.reset();
    for (const auto& waiter : waiters) {
        waiter.complete();
    }
}

void http_server_state::subscribe_closed(runtime_control_completion::receipt receipt) {
    bool already_closed = false;
    with_locked_vector_capacity(
        closed_mutex_, closed_waiters_,
        [&]() -> std::size_t {
        if (closed_) {
            already_closed = true;
            return 0;
        }
        if (closed_waiters_.size() < closed_waiters_.capacity()) {
            closed_waiters_.push_back(std::move(receipt));
            return 0;
        }
        return locked_vector_growth_capacity(closed_waiters_.capacity());
    },
        [this]() noexcept {
        return !closed_;
    });
    if (already_closed) {
        receipt.complete();
    }
}

void http_server_state::request_close(const std::shared_ptr<http_server_group_state>& group) noexcept {
    const auto prior = close_gate_.exchange(close_gate::closing, std::memory_order_acq_rel);
    if (prior == close_gate::closing) {
        return;
    }
    closing_.store(true, std::memory_order_release);
    if (prior == close_gate::untouched) {
#if defined(_WIN32)
        // Startup touches every member before it can launch the acceptor.
        if (group->retiring_members_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            group->acceptor_->request_stop();
        }
#endif
        finish_closed();
        return;
    }
    if (worker_.is_current()) {
        begin_close(group);
        return;
    }
    try {
        // The registered stop callback keeps a touched worker alive until
        // finish_closed(), even after it has sealed loop-level cleanup posts.
        if (!worker_.defer_completion([self = shared_from_this(), group] {
            self->begin_close(group);
        })) {
            std::terminate();
        }
    } catch (...) {
        std::terminate();
    }
}

void http_server_state::begin_close(std::shared_ptr<http_server_group_state> group) noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
    stop_.request_stop();
    phase_ = http_server_worker_state::stopped;
    connections_.stop();
    capabilities_.close_now();
    try {
        auto operation = cleanup(*group);
        ruvia::async_start(std::move(operation), asio::bind_executor(asio_executor(worker_), [self = shared_from_this(), group = std::move(group)](std::exception_ptr failure) noexcept {
            if (failure) {
                {
                    std::lock_guard lock(self->failure_mutex_);
                    if (!self->failure_) {
                        self->failure_ = failure;
                    }
                }
                group->record_failure(failure);
            }
            self->finish_closed();
        }));
    } catch (...) {
        std::terminate();
    }
}

task<void> http_server_state::cleanup([[maybe_unused]] http_server_group_state& group) {
    while (starting_ || controls_) {
        co_await changed_.wait();
    }
    std::exception_ptr failure;
    try {
        co_await tasks_.join();
    } catch (...) {
        failure = std::current_exception();
    }
    try {
        co_await capabilities_.stop();
    } catch (...) {
        if (!failure) {
            failure = std::current_exception();
        }
    }
    capabilities_.release_retained_io();
    routes_->reset();
    controllers_.reset();
    route_plan_.reset();
    options_.document_root_.bind_standalone(nullptr, nullptr);
    current_document_root_.reset();
    retired_document_roots_.clear();
    document_root_.reset();
    connections_.retire_tls();
    // Drivers borrow through options_. Unlink them before running any
    // user-owned callback destructors on this worker.
    {
        const http_server_callbacks empty;
        options_.use_callbacks(empty);
        callbacks_ = {};
    }
#if defined(_WIN32)
    // The last member owns native shutdown. Earlier members can retire their
    // loops as soon as local sessions are gone, without a round trip to them.
    if (group.retiring_members_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        acceptor_->request_stop();
        co_await acceptor_->join(worker_);
    }
#endif
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia::detail
