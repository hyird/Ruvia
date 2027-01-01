#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

#include <asio/bind_executor.hpp>

#include "file/static_root_publisher.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/task.h"
#include "server/http_server_internal.h"

namespace ruvia::detail {

http_server_state::http_server_state(worker_ref worker, const http_server_options& options, std::size_t index
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    std::shared_ptr<http3_worker_directory> directory
#endif
    ) :
    worker_(require_worker(std::move(worker))),
    options_(options),
    inbound_budget_(options_.server_.max_inbound_buffer_bytes_per_worker_),
    tasks_(worker_),
    capabilities_(worker_, options_),
    connections_(asio_context(worker_), worker_, routes_, capabilities_, options_, token_, phase_, tasks_, {}, {.target_ = this, .invoke_ = &fail}, index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        {.directory_ = directory.get(), .worker_index_ = index}
#endif
        ),
    changed_(worker_) {
    options_.inbound_budget_ = &inbound_budget_;
    options_.codecs_ = &codecs_;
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
        if (!closing()) {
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
    if (closing()) {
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
    self.fatal_count_.fetch_add(1, std::memory_order_relaxed);
    if (self.record_failure(error)) {
        fail_server_group(self.group_, error);
    }
}

bool http_server_state::record_failure(const std::exception_ptr& error) noexcept {
    std::exception_ptr first;
    {
        std::lock_guard lock(failure_mutex_);
        if (!failure_) {
            failure_ = error;
            return true;
        }
        first = failure_;
    }
    if (!equivalent_failures(first, error)) {
        report_unhandled_failure("HTTP server", error);
    }
    return false;
}

task<void> http_server_state::prepare_start_owned(std::shared_ptr<http_server_state> self, const http_server_group_state& group, worker_capability_definitions capabilities, http_server_listener_sessions prepared) {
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
        self->connections_.prepare(group.route_plan_.get());
        self->require_open();
        self->connections_.prepare_listeners(group.listeners_.entries(), std::move(prepared)
#if defined(RUVIA_ENABLE_HTTP3)
                                                                             ,
            self->directory_.get()
#endif
        );
        co_await self->capabilities_.start(std::move(capabilities));
        if (!self->token_.stop_requested()) {
            self->capabilities_.activate_retained_io();
        }
        self->require_open();
        if (self.get() == &group.member() && group.configuration_->schedules_static_root_refresh()) {
            self->tasks_.spawn(static_root_publisher_state::run_periodic(group.static_root_, self->worker_, self->token_));
        }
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
        (void)co_await state->closed_.wait_for_cleanup(state->worker_);
    }
}

void http_server_state::finish_closed() noexcept {
    worker_stop_registration registration;
    {
        std::lock_guard lock(closed_mutex_);
        std::swap(stop_registration_, registration);
    }
    registration.reset();
    closed_.set();
}

void http_server_state::request_close(const std::shared_ptr<http_server_group_state>& group) noexcept {
    const auto prior = close_gate_.exchange(close_gate::closing, std::memory_order_acq_rel);
    if (prior == close_gate::closing) {
        return;
    }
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
            if (failure && self->record_failure(failure)) {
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
        auto teardown = std::current_exception();
        if (!failure) {
            failure = std::move(teardown);
        } else if (!equivalent_failures(failure, teardown)) {
            report_unhandled_failure("HTTP server capability teardown", std::move(teardown));
        }
    }
    capabilities_.release_retained_io();
    connections_.retire_tls();
    routes_.reset();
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
