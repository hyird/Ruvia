#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/ip/tcp.hpp>

#include "http_server_internal.h"
#include "locked_vector_ops.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/task.h"

namespace ruvia::detail {
namespace {

http_server_options standalone_options(const server_config& config, std::size_t count) {
    http_server_options options;
    options.set_server(config);
    options.worker_count_ = count;
    return options;
}

}  // namespace

http_server_state::http_server_state(event_loop_ref loop, const server_config& config, std::size_t index, std::size_t count
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    std::shared_ptr<http3_worker_directory> directory
#endif
    ) :
    loop_(require_loop(std::move(loop))),
    worker_(loop_.worker()),
    options_(standalone_options(config, count)),
    inbound_budget_(options_.server_.max_inbound_buffer_bytes_per_worker_),
    tasks_(worker_),
    capabilities_(loop_, {}, options_, route_table::empty()),
    connections_(asio_context(loop_), worker_, route_table::empty(), capabilities_, options_, token_, phase_, tasks_, {}, {.target_ = this, .invoke_ = &fail}, index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        {.directory_ = directory.get(), .worker_index_ = index}
#endif
        ),
    services_(),
    changed_(worker_)
#if defined(_WIN32)
    ,
    worker_index_(index)
#endif
{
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
    auto registration = loop_.on_stop([weak = weak_from_this()] {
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
    std::size_t index;
    try {
        require_current();
        if (!mark_worker_touched()) {
            throw std::logic_error("HTTP server is closing");
        }
        require_running();
        index = find(listener_target(endpoint));
    } catch (...) {
        close_native_socket(socket);
        throw;
    }
    connections_.adopt_connection(index, socket, options);
}

bool http_server_state::close_connection(std::uint64_t id) {
    require_current();
    if (!mark_worker_touched()) {
        throw std::logic_error("HTTP server is closing");
    }
    require_running();
    return connections_.close_connection(id);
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

event_loop_ref http_server_state::require_loop(event_loop_ref loop) {
    if (!loop.valid()) {
        throw std::invalid_argument("HTTP server requires a valid event loop");
    }
    return loop;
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

std::size_t http_server_state::find(const asio::ip::tcp::endpoint& target) const {
    for (std::size_t index = 0; index != services_.size(); ++index) {
        if (services_[index].active_ && services_[index].published_ && services_[index].definition_.endpoint_ == target) {
            return index;
        }
    }
    throw std::invalid_argument("no connection service serves this endpoint");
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

void http_server_state::validate_new(const http_server_listener_definitions& definitions_value) const {
    require_open();
    for (const auto& existing : services_) {
        if (existing.active_) {
            check_listener_endpoint_conflict(existing.definition_, definitions_value);
        }
    }
}

void http_server_state::append(const http_server_listener_definitions& definitions_value, bool external) {
    validate_new(definitions_value);
    services_.reserve(services_.size() + definitions_value.size());
    // Clone before mutating the live list.
    std::vector<service> added;
    added.reserve(definitions_value.size());
    auto next = http3_slots_;
    const auto assigned_http3 = assign_http3_slots(definitions_value, next);
    for (std::size_t index = 0; index != definitions_value.size(); ++index) {
        added.push_back({definitions_value[index].clone(), external, true, assigned_http3[index]});
    }
    for (auto& entry : added) {
        services_.push_back(std::move(entry));
    }
    http3_slots_ = next;
}

#if defined(_WIN32)
template <typename callable_type>
task<void> http_server_state::on_acceptor(std::shared_ptr<http_server_state> self, callable_type callable) {
    return run_posted_control(
        self->worker_, [self](auto command) {
        return self->acceptor_->post_control(std::move(command));
    }, [self, callable = std::move(callable)](const auto& receipt) mutable {
        try {
            callable();
            receipt.complete();
        } catch (...) {
            receipt.complete(std::current_exception());
        }
    }, "HTTP server acceptor is stopping");
}
#endif

void http_server_state::prepare_local_service(std::size_t index, prepared_http_server_session session) {
    auto& configured = services_[index];
#if defined(RUVIA_ENABLE_HTTP3)
    connections_.prepare_listener(index, configured.http3_slot_, configured.definition_, configured.external_, std::move(session), directory_.get());
#else
    connections_.prepare_listener(index, configured.http3_slot_, configured.definition_, configured.external_, std::move(session));
#endif
}

task<void> http_server_state::prepare_start_owned(std::shared_ptr<http_server_state> self, http_server_listener_sessions prepared) {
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
        self->connections_.prepare();
        for (std::size_t index = 0; index != prepared.size(); ++index) {
            self->require_open();
            if (!self->services_[index].active_) {
                continue;
            }
            self->prepare_local_service(index, std::move(prepared[index]));
#if defined(_WIN32)
            if (!self->services_[index].external_ && self->worker_index_ == 0) {
                co_await on_acceptor(self, [self, index] {
                    auto& entry = self->services_[index];
#if defined(RUVIA_ENABLE_HTTP3)
                    self->acceptor_->prepare_listener(index, entry.http3_slot_, entry.definition_, self->directory_.get());
#else
                    self->acceptor_->prepare_listener(index, entry.http3_slot_, entry.definition_);
#endif
                });
            }
#endif
            self->services_[index].definition_.inherited_sockets_.reset();
        }
        co_await self->capabilities_.start();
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
    event_loop_stop_registration registration;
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
        ruvia::async_start(std::move(operation), asio::bind_executor(asio_executor(loop_), [self = shared_from_this(), group = std::move(group)](std::exception_ptr failure) noexcept {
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
