#include "ruvia/http_server.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/error.hpp>
#include <asio/ip/address.hpp>
#include <asio/post.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/verify_mode.hpp>

#include "connection_lifecycle.h"
#include "response_coding_policy.h"
#include "runtime_control.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/controller.h"
#include "ruvia/crypto.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_header.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "server_listener.h"
#include "server_listener_backend.h"
#include "server_options.h"
#include "tls.h"
#include "tls_server.h"
#include "worker_capabilities.h"
#include "worker_connections.h"

#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_endpoint.h"
#include "ruvia/http3_connection.h"
#endif
#if defined(_WIN32)
#include "windows_acceptor.h"
#endif

namespace ruvia::detail {
namespace {

http_server_options standalone_options(const server_config& config, std::size_t count) {
    http_server_options options;
    options.set_server(config);
    options.worker_count_ = count;
    return options;
}

struct owned_endpoint final {
    std::string address_;
    port_number port_;
    explicit owned_endpoint(const listener_endpoint& endpoint) :
        address_(endpoint.address_.view()),
        port_(endpoint.port_) {}
    listener_endpoint view() const {
        return {.address_ = address_, .port_ = port_};
    }
};

struct socket_owner final {
    native_socket socket_;
    explicit socket_owner(native_socket socket) noexcept :
        socket_(socket) {}
    socket_owner(socket_owner&& other) noexcept :
        socket_(std::exchange(other.socket_, invalid_native_socket)) {}
    socket_owner(const socket_owner&) = delete;
    ~socket_owner() {
        close_native_socket(socket_);
    }
};

struct owned_adopt_options final {
    std::vector<std::byte> prefix_{};
    std::optional<ip_endpoint> remote_;
    explicit owned_adopt_options(adopt_options options) :
        prefix_(options.prefix_.begin(), options.prefix_.end()),
        remote_(options.remote_) {}
    adopt_options view() const noexcept {
        return {.prefix_ = prefix_, .remote_ = remote_};
    }
};

using definitions = std::vector<http_server_listener_definition>;
using sessions = std::vector<prepared_http_server_session>;
struct listener_candidate final {
    definitions definitions_{};
    std::vector<sessions> sessions_;
};

void append_listener_definitions(definitions& result, owned_listen_configs& input, bool external, listener_validation_options validation, std::chrono::steady_clock::time_point origin) {
    for (auto& entry : input.configs_) {
        if (!entry.dispatch_) {
            if (validation.connection_ == validation.request_stream_) {
                throw std::invalid_argument("standalone listener requires an unambiguous callback or explicit dispatch");
            }
            entry.dispatch_ = validation.connection_ ? listener_dispatch::connection : listener_dispatch::request_stream;
        }
    }
    auto loaded = input.load();
    for (const auto& definition : loaded) {
        if (!definition.connection_ && !definition.request_stream_ && !std::holds_alternative<http_server_listener_definition::redirect_http_to_https>(definition.transport_)) {
            throw std::invalid_argument("HTTP server requires request_stream or connection dispatch");
        }
        if (external && (definition.http3_ || definition.inherited_sockets_ || std::holds_alternative<http_server_listener_definition::redirect_http_to_https>(definition.transport_))) {
            throw std::invalid_argument("an externally accepted service cannot own a listener or redirect");
        }
        ensure_new_listener_endpoints(result, std::span<const http_server_listener_definition>(&definition, 1));
        result.push_back(validate_run_listener(definition, validation, origin));
    }
}

bool needs_tls_preparation(const std::vector<std::shared_ptr<owned_listen_configs>>& inputs, const definitions& existing = {}) {
    for (const auto& input : inputs) {
        if (input->needs_tls_preparation()) {
            return true;
        }
    }
    for (const auto& definition : existing) {
        if (std::holds_alternative<http_server_listener_definition::tls>(definition.transport_)) {
            return true;
        }
    }
    return false;
}

void require_caller_accepting(const worker_ref& caller) {
    if (!caller.is_current() || !caller.accepting()) {
        throw std::logic_error("HTTP server caller is not running");
    }
}

// Posts one receipt-completing command and joins it. Every closure owns its
// receipt, including a spawned coroutine callback; a failed post is joined as
// well, before any borrowed command state dies.
template <typename post_type, typename command_type>
task<void> run_posted_control(worker_ref caller, post_type post, command_type command, const char* stopped_message) {
    runtime_control_completion completion(std::move(caller));
    bool posted = false;
    std::exception_ptr posting_failure;
    try {
        posted = post(completion.make_command(std::move(command)));
    } catch (...) {
        posting_failure = std::current_exception();
    }
    co_await completion.wait();
    if (auto failure = listener_control_round_failure(completion, posted, 1, stopped_message, posting_failure)) {
        std::rethrow_exception(failure);
    }
}

void close_server_group(const std::weak_ptr<http_server_group_state>& group) noexcept;
void fail_server_group(const std::weak_ptr<http_server_group_state>& group, const std::exception_ptr& failure) noexcept;

}  // namespace

class http_server_state final : public std::enable_shared_from_this<http_server_state> {
    struct service final {
        http_server_listener_definition definition_{{}};
        bool external_{};
        bool active_{};
        std::optional<std::size_t> http3_slot_;
        bool published_{false};
    };
    struct activity final {
        http_server_state& self_;
        explicit activity(http_server_state& self) :
            self_(self) {
            ++self_.controls_;
        }
        ~activity() {
            --self_.controls_;
            self_.changed_.notify();
        }
    };

public:
    http_server_state(event_loop_ref loop, const server_config& config, std::size_t index, std::size_t count
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        std::shared_ptr<http3_worker_directory> directory = {}
#endif
        ) :
        loop_(require_loop(std::move(loop))),
        worker_(loop_.worker()),
        options_(standalone_options(config, count)),
        inbound_budget_(options_.server_.max_inbound_buffer_bytes_per_worker_),
        tasks_(worker_),
        capabilities_(loop_, {}, {.max_decoded_body_bytes_ = options_.server_.max_buffered_body_bytes_, .request_target_policy_ = options_.server_.request_target_policy_, .http_client_worker_ = options_.server_.http_client_worker_, .trusted_proxies_ = &options_.trusted_proxies_, .precompressed_static_files_ = options_.compression_.has_value(), .file_io_timeout_ = options_.server_.write_timeout_, .connection_failure_ = &options_.connection_failure_}),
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
    ~http_server_state() {
        if (failure_ && !failure_observed_) {
            report_unhandled_failure("HTTP server", failure_);
        }
    }
    void bind_stop() {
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
    void adopt(const listener_endpoint& endpoint, native_socket socket, adopt_options options) {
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
    bool close_connection(std::uint64_t id) {
        require_current();
        if (!mark_worker_touched()) {
            throw std::logic_error("HTTP server is closing");
        }
        require_running();
        return connections_.close_connection(id);
    }
    [[nodiscard]] bool mark_worker_touched() noexcept {
        auto expected = close_gate::untouched;
        if (close_gate_.compare_exchange_strong(expected, close_gate::touched, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
        return expected == close_gate::touched;
    }
    void request_close(const std::shared_ptr<http_server_group_state>& group) noexcept;
    http_server_stats stats() const {
        auto result = connections_.stats();
        result.worker_failures_ = fatal_count_.load(std::memory_order_relaxed);
        return result;
    }
    const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class http_server_group_state;
    static event_loop_ref require_loop(event_loop_ref loop) {
        if (!loop.valid()) {
            throw std::invalid_argument("HTTP server requires a valid event loop");
        }
        return loop;
    }
    void require_current() const {
        if (!worker_.is_current()) {
            throw std::logic_error("HTTP server operation must run on its bound event loop");
        }
    }
    void require_open() const {
        if (closing_.load(std::memory_order_acquire)) {
            throw std::logic_error("HTTP server is closing");
        }
    }
    void require_running() const {
        require_open();
        if (!started_ || starting_) {
            throw std::logic_error("HTTP server is not started");
        }
    }
    std::size_t find(const asio::ip::tcp::endpoint& target) const {
        for (std::size_t index = 0; index != services_.size(); ++index) {
            if (services_[index].active_ && services_[index].published_ && services_[index].definition_.endpoint_ == target) {
                return index;
            }
        }
        throw std::invalid_argument("no connection service serves this endpoint");
    }
    static void fail(void* target, const std::exception_ptr& error) noexcept {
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
    void validate_new(const definitions& definitions_value) const {
        require_open();
        for (const auto& existing : services_) {
            if (existing.active_) {
                ensure_new_listener_endpoints(std::span<const http_server_listener_definition>(&existing.definition_, 1), definitions_value);
            }
        }
    }
    void append(const definitions& definitions_value, bool external) {
        validate_new(definitions_value);
        services_.reserve(services_.size() + definitions_value.size());
        // Clone before mutating the live list.
        std::vector<service> added;
        added.reserve(definitions_value.size());
        auto next = http3_slots_;
        for (const auto& definition : definitions_value) {
            const auto slot = definition.http3_ ? std::optional<std::size_t>(next++) : std::nullopt;
            added.push_back({definition.clone(), external, true, slot});
        }
        for (auto& entry : added) {
            services_.push_back(std::move(entry));
        }
        http3_slots_ = next;
    }
#if defined(_WIN32)
    template <typename callable_type>
    static task<void> on_acceptor(std::shared_ptr<http_server_state> self, callable_type callable) {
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
#if defined(_WIN32)
    static task<void> prepare_range(std::shared_ptr<http_server_state> self, std::size_t first, sessions prepared) {
        for (std::size_t offset = 0; offset != prepared.size(); ++offset) {
            self->require_open();
            const auto index = first + offset;
            auto& configured = self->services_[index];
            if (!configured.active_) {
                continue;
            }
#if defined(RUVIA_ENABLE_HTTP3)
            self->connections_.prepare_listener(index, configured.http3_slot_, configured.definition_, configured.external_, std::move(prepared[offset]), self->directory_.get());
#else
            self->connections_.prepare_listener(index, configured.http3_slot_, configured.definition_, configured.external_, std::move(prepared[offset]));
#endif
            if (!configured.external_ && self->worker_index_ == 0) {
                co_await on_acceptor(self, [self, index] {
                    auto& entry = self->services_[index];
#if defined(RUVIA_ENABLE_HTTP3)
                    self->acceptor_->prepare_listener(index, entry.http3_slot_, entry.definition_, self->directory_.get());
#else
                    self->acceptor_->prepare_listener(index, entry.http3_slot_, entry.definition_);
#endif
                });
            }
            configured.definition_.inherited_sockets_.reset();
        }
        co_return;
    }
#else
    static void prepare_range(http_server_state& self, std::size_t first, sessions prepared) {
        for (std::size_t offset = 0; offset != prepared.size(); ++offset) {
            self.require_open();
            const auto index = first + offset;
            auto& configured = self.services_[index];
            if (!configured.active_) {
                continue;
            }
#if defined(RUVIA_ENABLE_HTTP3)
            self.connections_.prepare_listener(index, configured.http3_slot_, configured.definition_, configured.external_, std::move(prepared[offset]), self.directory_.get());
#else
            self.connections_.prepare_listener(index, configured.http3_slot_, configured.definition_, configured.external_, std::move(prepared[offset]));
#endif
            configured.definition_.inherited_sockets_.reset();
        }
    }
#endif
    static task<void> prepare_start_owned(std::shared_ptr<http_server_state> self, sessions prepared) {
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
#if defined(_WIN32)
            co_await prepare_range(self, 0, std::move(prepared));
#else
            prepare_range(*self, 0, std::move(prepared));
#endif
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
    static task<void> close_on_loop_stop(std::weak_ptr<http_server_state> owner) {
        if (auto state = owner.lock()) {
            state->require_current();
            close_server_group(state->group_);
            runtime_control_completion completion(state->worker_);
            state->subscribe_closed(completion.make_receipt());
            co_await completion.wait();
            (void)completion.failure();
        }
    }
    void finish_closed() noexcept {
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
    void subscribe_closed(runtime_control_completion::receipt receipt) {
        for (;;) {
            std::vector<runtime_control_completion::receipt> grown;
            std::size_t needed_capacity = 0;
            {
                std::lock_guard lock(closed_mutex_);
                if (closed_) {
                    break;
                }
                if (closed_waiters_.size() < closed_waiters_.capacity()) {
                    closed_waiters_.push_back(std::move(receipt));
                    return;
                }
                needed_capacity = (std::max)(closed_waiters_.capacity() * 2U, std::size_t{4});
            }
            grown.reserve(needed_capacity);
            std::vector<runtime_control_completion::receipt> retired;
            {
                std::lock_guard lock(closed_mutex_);
                if (!closed_ && closed_waiters_.capacity() < grown.capacity()) {
                    for (auto& existing : closed_waiters_) {
                        grown.push_back(std::move(existing));
                    }
                    retired.swap(closed_waiters_);
                    closed_waiters_.swap(grown);
                }
            }
        }
        receipt.complete();
    }
    void begin_close(std::shared_ptr<http_server_group_state> group) noexcept;
    task<void> cleanup(http_server_group_state& group);

    event_loop_ref loop_;
    worker_ref worker_;
    http_server_callbacks callbacks_;
    http_server_options options_;
    inbound_buffer_budget inbound_budget_;
    worker_codecs codecs_;
    stop_source stop_;
    stop_token token_{stop_.token()};
    http_server_worker_state phase_{http_server_worker_state::fresh};
    task_group tasks_;
    worker_capabilities capabilities_;
#if defined(RUVIA_ENABLE_HTTP3)
    std::shared_ptr<http3_worker_directory> directory_;
#endif
#if defined(_WIN32)
    windows_acceptor* acceptor_{};
#endif
    worker_connections connections_;
    std::vector<service> services_;
    std::size_t http3_slots_{};
    worker_signal changed_;
    std::size_t controls_{};
    enum class close_gate : std::uint8_t {
        untouched,
        touched,
        closing,
    };

    bool starting_{};
    bool started_{};
    std::atomic<close_gate> close_gate_{close_gate::untouched};
    std::atomic<bool> closing_{};
    std::mutex closed_mutex_;
    bool closed_{};
    std::vector<runtime_control_completion::receipt> closed_waiters_;
    std::mutex failure_mutex_;
    std::exception_ptr failure_;
    bool failure_observed_{};
    std::atomic<std::size_t> fatal_count_{};
#if defined(_WIN32)
    // Worker 0 prepares the shared native listeners.
    std::size_t worker_index_{};
#endif
    // Published for all members before any stop callback is registered.
    std::weak_ptr<http_server_group_state> group_;
    // Guarded by closed_mutex_; retained until cleanup finishes on either path.
    event_loop_stop_registration stop_registration_;
};

class http_server_group_state final : public server_listener_backend<http_server_group_state>, public std::enable_shared_from_this<http_server_group_state> {
public:
    http_server_group_state(std::span<const event_loop_ref> loops, http_server_callbacks_factory callbacks, server_config config) :
        callbacks_factory_(std::move(callbacks))
#if defined(_WIN32)
        ,
        retiring_members_(loops.size())
#endif
        ,
        listener_validation_{.worker_count_ = loops.size(), .connection_ = false, .request_stream_ = false} {
        if (!callbacks_factory_) {
            throw std::invalid_argument("HTTP server group requires a callback factory");
        }
        if (loops.empty()) {
            throw std::invalid_argument("HTTP server group requires at least one event loop");
        }
        for (std::size_t index = 0; index != loops.size(); ++index) {
            if (!loops[index].valid() || !loops[index].worker().accepting()) {
                throw std::invalid_argument("HTTP server group requires valid event loops");
            }
            for (std::size_t previous = 0; previous != index; ++previous) {
                if (loops[index].worker().id() == loops[previous].worker().id()) {
                    throw std::invalid_argument("HTTP server group requires distinct event loops");
                }
            }
        }
#if defined(RUVIA_ENABLE_HTTP3)
        directory_ = std::make_shared<http3_worker_directory>(loops.size());
#endif
        workers_.reserve(loops.size());
        for (std::size_t index = 0; index != loops.size(); ++index) {
#if defined(RUVIA_ENABLE_HTTP3)
            auto worker = std::make_shared<http_server_state>(loops[index], config, index, loops.size(), directory_);
#else
            auto worker = std::make_shared<http_server_state>(loops[index], config, index, loops.size());
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            directory_->bind_worker(index, worker->worker_);
#endif
            workers_.push_back(std::move(worker));
        }
#if defined(_WIN32)
        acceptor_ = std::make_unique<windows_acceptor>(std::span<const http_server_listener_definition>{}, loops.size(),
#if defined(RUVIA_ENABLE_HTTP3)
            directory_.get(),
#endif
            worker_failure_sink{.target_ = this, .invoke_ = [](void* target, const std::exception_ptr& error) noexcept {
            auto& self = *static_cast<http_server_group_state*>(target);
            http_server_state::fail(self.workers_.front().get(), error);
        }});
        for (std::size_t index = 0; index != workers_.size(); ++index) {
            workers_[index]->acceptor_ = acceptor_.get();
            workers_[index]->connections_.bind_acceptor(*acceptor_);
            auto target = workers_[index]->connections_.acceptor_target();
            target.lifetime_ = workers_[index];
            acceptor_->bind_worker(index, std::move(target));
        }
#endif
    }
    void bind_stop() {
        const auto group = weak_from_this();
        for (const auto& worker : workers_) {
            worker->group_ = group;
        }
        try {
            for (const auto& worker : workers_) {
                worker->bind_stop();
            }
        } catch (...) {
            close();
            throw;
        }
    }
    void stage(listen_config_source source, listener_stage operation) {
        std::vector<native_socket> unowned_sockets;
        unowned_sockets.reserve(owned_listen_configs::count_inherited_sockets(source));
        bool open = true;
        bool started = false;
        bool repeated = false;
        {
            std::lock_guard lock(config_mutex_);
            const auto owns_socket = [this](native_socket socket) noexcept {
                return owns_staged_listener_socket(socket);
            };
            open = is_open();
            started = startup_requested_;
            repeated = owned_listen_configs::scan_inherited_sockets(source, owns_socket, unowned_sockets);
        }
        if (!open) {
            owned_listen_configs::discard_rejected_source(source, unowned_sockets);
            require_open();
        }
        if (started) {
            owned_listen_configs::discard_rejected_source(source, unowned_sockets);
            throw std::logic_error(operation == listener_stage::replace ? "set_listeners() is only available before HTTP server group startup" : "listen() is only available before HTTP server group startup");
        }
        if (repeated) {
            owned_listen_configs::discard_rejected_source(source, unowned_sockets);
            throw std::invalid_argument("a listener socket was handed over twice");
        }

        auto prepared = std::make_shared<owned_listen_configs>();
        prepared->acquire_unowned(source);
        if (prepared->configs_.empty()) {
            throw std::invalid_argument("listen config list must not be empty");
        }

        std::vector<std::shared_ptr<owned_listen_configs>> retired;
        if (operation == listener_stage::replace) {
            retired.reserve(1U);
        }
        for (;;) {
            std::size_t needed_staged = 0;
            bool committed = false;
            {
                std::lock_guard lock(config_mutex_);
                const auto owns_socket = [this](native_socket socket) noexcept {
                    return owns_staged_listener_socket(socket);
                };
                if (!is_open()) {
                    prepared->disown_matching_sockets(owns_socket);
                    require_open();
                }
                if (startup_requested_) {
                    prepared->disown_matching_sockets(owns_socket);
                    throw std::logic_error(operation == listener_stage::replace ? "set_listeners() is only available before HTTP server group startup" : "listen() is only available before HTTP server group startup");
                }
                if (prepared->has_matching_socket(owns_socket)) {
                    prepared->disown_matching_sockets(owns_socket);
                    throw std::invalid_argument("a listener socket was handed over twice");
                }
                if (operation == listener_stage::append) {
                    for (const auto& existing : staged_) {
                        ensure_distinct_listen_endpoints(*existing, *prepared);
                    }
                    if (staged_.size() == staged_.capacity()) {
                        needed_staged = (std::max)(staged_.capacity() * 2U, std::size_t{4});
                    } else {
                        staged_.push_back(std::move(prepared));
                        committed = true;
                    }
                } else {
                    retired.push_back(std::move(prepared));
                    retired.swap(staged_);
                    committed = true;
                }
            }
            if (committed) {
                return;
            }
            std::vector<std::shared_ptr<owned_listen_configs>> grown_staged;
            grown_staged.reserve(needed_staged);
            std::vector<std::shared_ptr<owned_listen_configs>> retired_growth;
            {
                std::lock_guard lock(config_mutex_);
                require_open();
                if (startup_requested_) {
                    throw std::logic_error("listen() is only available before HTTP server group startup");
                }
                if (staged_.capacity() < grown_staged.capacity()) {
                    for (auto& existing : staged_) {
                        grown_staged.push_back(std::move(existing));
                    }
                    retired_growth.swap(staged_);
                    staged_.swap(grown_staged);
                }
            }
        }
    }
    [[nodiscard]] owned_listen_configs own_listener_configs(listen_config_source source) {
        std::vector<native_socket> unowned_sockets;
        unowned_sockets.reserve(owned_listen_configs::count_inherited_sockets(source));
        bool repeated = false;
        {
            std::lock_guard lock(config_mutex_);
            const auto owns_socket = [this](native_socket socket) noexcept {
                return owns_staged_listener_socket(socket);
            };
            repeated = owned_listen_configs::scan_inherited_sockets(source, owns_socket, unowned_sockets);
        }
        if (repeated) {
            owned_listen_configs::discard_rejected_source(source, unowned_sockets);
            throw std::invalid_argument("a listener socket was handed over twice");
        }
        owned_listen_configs input;
        input.acquire_unowned(source);
        return input;
    }
    void clear_staged() {
        require_open();
        std::vector<std::shared_ptr<owned_listen_configs>> retired;
        bool rejected_started = false;
        {
            std::lock_guard lock(config_mutex_);
            require_open();
            if (startup_requested_) {
                rejected_started = true;
            } else {
                retired.swap(staged_);
            }
        }
        if (rejected_started) {
            throw std::logic_error("listen() is only available before HTTP server group startup");
        }
    }
    void clear_trusted_proxies() {
        {
            std::lock_guard lock(config_mutex_);
            require_open();
            if (startup_requested_) {
                throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
            }
        }
        std::vector<http_client_ip_extractor> candidates(workers_.size());
        std::optional<std::vector<http_client_ip_extractor>> retired;
        {
            std::lock_guard lock(config_mutex_);
            require_open();
            if (startup_requested_) {
                throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
            }
            retired = std::exchange(staged_trusted_proxies_, std::move(candidates));
        }
    }
    void trusted_proxies(trusted_proxy_config config) {
        {
            std::lock_guard lock(config_mutex_);
            require_open();
            if (startup_requested_) {
                throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
            }
        }
        http_server_options validated;
        validated.set_trusted_proxies(config);
        std::vector<http_client_ip_extractor> candidates;
        candidates.reserve(workers_.size());
        for (std::size_t index = 0; index != workers_.size(); ++index) {
            candidates.emplace_back();
            candidates.back() = validated.trusted_proxies_;
        }
        std::optional<std::vector<http_client_ip_extractor>> retired;
        {
            std::lock_guard lock(config_mutex_);
            require_open();
            if (startup_requested_) {
                throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
            }
            retired = std::exchange(staged_trusted_proxies_, std::move(candidates));
        }
    }
    task<void> start(worker_ref caller) {
        return start_owned(shared_from_this(), std::move(caller));
    }
    task<void> add_connection_service(worker_ref caller, owned_listen_configs input) {
        return add_connection_service_owned(shared_from_this(), std::move(caller), std::move(input));
    }
    task<void> adopt(worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options) {
        return adopt_owned(shared_from_this(), std::move(caller), index, std::move(endpoint), std::move(socket), std::move(options));
    }
    task<void> shutdown(worker_ref caller) {
        return shutdown_owned(shared_from_this(), std::move(caller));
    }
    void record_failure(const std::exception_ptr& failure) noexcept {
        {
            std::lock_guard lock(failure_mutex_);
            if (!failure_) {
                failure_ = failure;
            }
        }
        close();
    }
    void close() noexcept {
#if defined(_WIN32)
        acceptor_->stop_admission();
#endif
        if (closing_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const auto group = shared_from_this();
        for (const auto& worker : workers_) {
            worker->request_close(group);
        }
    }
    std::size_t worker_count() const noexcept {
        return workers_.size();
    }
    const worker_ref& worker(std::size_t index) const {
        return workers_.at(index)->worker_;
    }
    // The single-loop host borrows its sole member for owner-local adoption
    // and worker identity. Awaited controls share the group coordination chain.
    http_server_state& member() const noexcept {
        return *workers_.front();
    }

private:
    friend class http_server_state;
    friend class server_listener_backend<http_server_group_state>;

    [[nodiscard]] bool owns_staged_listener_socket(native_socket socket) const noexcept {
        return std::ranges::any_of(staged_, [socket](const auto& input) {
            return input->owns_socket(socket);
        });
    }

    struct group_listener_entry final {
        http_server_listener_definition definition_;
        std::size_t slot_{0};
        bool external_{false};
        bool active_{true};
    };

    struct empty_pin final {
        [[nodiscard]] explicit operator bool() const noexcept {
            return true;
        }
    };

    [[nodiscard]] std::shared_ptr<http_server_group_state> pin_backend() const noexcept {
        return std::const_pointer_cast<http_server_group_state>(shared_from_this());
    }

    [[nodiscard]] runtime_control_gate& control_gate() noexcept {
        return gate_;
    }

    [[nodiscard]] empty_pin pin_running_runtime(const char*) const {
        require_running();
        return {};
    }

    [[nodiscard]] empty_pin try_pin_stats_runtime() const noexcept {
        return {};
    }

    [[nodiscard]] std::size_t stats_worker_count(empty_pin) const noexcept {
        return workers_.size();
    }

    [[nodiscard]] http_server_stats worker_stats(empty_pin, std::size_t worker_index) const {
        return workers_[worker_index]->stats();
    }

    void append_host_stats(empty_pin, http_server_stats& total) const {
#if defined(_WIN32)
        total.connections_refused_ += acceptor_->refused();
        total.accept_failures_ += acceptor_->accept_failures();
#else
        (void)total;
#endif
    }

    [[nodiscard]] std::size_t backend_worker_count(empty_pin) const noexcept {
        return workers_.size();
    }

    [[nodiscard]] bool backend_running(empty_pin) const noexcept {
        if (closing_.load(std::memory_order_acquire) || !started_) {
            return false;
        }
        return std::ranges::all_of(workers_, [](const auto& worker) {
            return worker->loop_.valid() && worker->loop_.worker().accepting();
        });
    }

    [[nodiscard]] bool post_worker_control(empty_pin, std::size_t worker_index, move_only_function<void()> command) const {
        return workers_[worker_index]->mark_worker_touched() && workers_[worker_index]->loop_.defer_cleanup(std::move(command));
    }

    [[nodiscard]] stop_token backend_stop_token(empty_pin) const noexcept {
        return workers_.front()->token_;
    }

#if defined(_WIN32)
    [[nodiscard]] windows_acceptor* backend_acceptor(empty_pin) const noexcept {
        return acceptor_.get();
    }
#endif

#if defined(RUVIA_ENABLE_HTTP3)
    [[nodiscard]] http3_worker_directory* backend_http3_directory(empty_pin) const noexcept {
        return directory_.get();
    }
#endif

    void validate_new_group_listeners(const definitions& definitions_value) const {
        require_open();
        for (const auto& existing : group_listeners_) {
            if (existing.active_) {
                ensure_new_listener_endpoints(std::span<const http_server_listener_definition>(&existing.definition_, 1), definitions_value);
            }
        }
    }

    [[nodiscard]] std::size_t find_group_listener(const asio::ip::tcp::endpoint& target) const {
        for (std::size_t index = 0; index != group_listeners_.size(); ++index) {
            if (group_listeners_[index].active_ && group_listeners_[index].definition_.endpoint_ == target) {
                return index;
            }
        }
        throw std::invalid_argument("no connection service serves this endpoint");
    }

    void collect_connection_waiters(empty_pin, const asio::ip::tcp::endpoint& target, std::vector<std::shared_ptr<connection_count>>& counts, std::vector<stop_token>& stops) const {
        require_running();
        counts.reserve(workers_.size());
        stops.reserve(workers_.size() + 1);
        for (const auto& worker : workers_) {
            counts.push_back(worker->connections_.listener_connections(target));
            stops.push_back(worker->token_);
        }
    }

    [[nodiscard]] bool close_worker_connection(empty_pin, std::size_t worker_index, std::uint64_t id) const {
        return workers_[worker_index]->close_connection(id);
    }

    [[nodiscard]] listener_slot_info resolve_listener_slot(empty_pin, const asio::ip::tcp::endpoint& target) const {
        require_running();
        const auto& entry = group_listeners_[find_group_listener(target)];
        return {
            .slot_ = entry.slot_,
            .is_https_ = std::holds_alternative<http_server_listener_definition::tls>(entry.definition_.transport_),
            .has_http3_ = entry.definition_.http3_.has_value(),
            .external_ = entry.external_,
        };
    }

    [[nodiscard]] std::size_t validate_replace_tls(empty_pin, const asio::ip::tcp::endpoint& target, const tls_config& config) const {
        require_running();
        const auto& entry = group_listeners_[find_group_listener(target)];
        const auto* policy = std::get_if<http_server_listener_definition::tls>(&entry.definition_.transport_);
        if (policy == nullptr) {
            throw std::invalid_argument("the connection service does not use TLS");
        }
        ensure_same_http_server_tls_policy(*policy, config);
        return entry.slot_;
    }

    void adopt_worker_tls(empty_pin, std::size_t worker_index, std::size_t slot, const std::shared_ptr<const http_server_tls_identities>& identities) const {
        auto& state = *workers_[worker_index];
        state.require_running();
        state.connections_.adopt_tls_identities(slot, identities);
        std::get<http_server_listener_definition::tls>(state.services_[slot].definition_.transport_).identities_ = identities;
    }

    void commit_replace_tls(empty_pin, const asio::ip::tcp::endpoint& target, std::shared_ptr<const http_server_tls_identities> identities, std::shared_ptr<const http_server_tls_identities>& retired) {
        require_running();
        auto& entry = group_listeners_[find_group_listener(target)];
        auto& stored = std::get<http_server_listener_definition::tls>(entry.definition_.transport_).identities_;
        retired = std::exchange(stored, std::move(identities));
    }

    void remove_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt, listener_remove_options options) const {
        auto& state = *workers_[worker_index];
        state.require_running();
        state.connections_.remove_listener(slot, std::move(receipt), options);
        state.services_[slot].active_ = false;
    }

    void commit_remove_listener(empty_pin, const asio::ip::tcp::endpoint& target, std::size_t, std::optional<http_server_listener_definition>& retired) {
        require_running();
        const auto index = find_group_listener(target);
        retired.emplace(std::move(group_listeners_[index].definition_));
        group_listeners_[index].active_ = false;
    }

#if !defined(_WIN32)
    [[nodiscard]] listener_socket_duplicates duplicate_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot) const {
        auto& state = *workers_[worker_index];
        state.require_running();
        return state.connections_.duplicate_listener(slot);
    }
#endif

    [[nodiscard]] task<listener_candidate> prepare_addition_candidate(empty_pin, worker_ref caller, owned_listen_configs input, bool external) {
        const auto validation = listener_validation_;
        const bool blocking = input.needs_tls_preparation();
        auto prepare_fn = [input = std::move(input), external, validation, origin = key_origin_, observe_client_hello = observe_client_hello_, prepare_sessions = started_]() mutable {
            listener_candidate candidate;
            append_listener_definitions(candidate.definitions_, input, external, validation, origin);
            // Before startup, an external service stages definitions only.
            if (prepare_sessions) {
                candidate.sessions_ = prepare_listener_sessions(candidate.definitions_, validation.worker_count_, observe_client_hello);
            }
            return candidate;
        };
        require_caller_accepting(caller);
        if (blocking) {
            co_return co_await run_listener_control_blocking(std::move(caller), std::move(prepare_fn));
        }
        co_return prepare_fn();
    }

    [[nodiscard]] task<listener_addition_slots> allocate_addition_slots(empty_pin, worker_ref caller, listener_candidate& candidate, bool external) {
        require_running();
        validate_new_group_listeners(candidate.definitions_);
        listener_addition_slots slots;
        slots.first_slot_ = listener_slots_;
        slots.external_ = external;
        slots.http3_slots_.reserve(candidate.definitions_.size());
        auto next_http3 = http3_slot_count_;
        for (const auto& definition : candidate.definitions_) {
            slots.http3_slots_.push_back(definition.http3_ ? std::optional<std::size_t>(next_http3++) : std::nullopt);
        }
        // Reserve IDs only. Install each worker's entries in its prepare round
        // so the shared discard round also covers partial worker installation.
        if (!caller.accepting()) {
            throw std::logic_error("HTTP server caller is stopping");
        }
        listener_slots_ += candidate.definitions_.size();
        http3_slot_count_ = next_http3;
        co_return slots;
    }

    void prepare_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::optional<std::size_t> http3_slot, listener_candidate& candidate, std::size_t definition_index, bool external) const {
        auto& state = *workers_[worker_index];
        state.require_open();
        auto definition = candidate.definitions_[definition_index].clone();
        // A failed batch can leave gaps on workers that did not prepare it.
        if (state.services_.size() <= slot) {
            state.services_.resize(slot + 1);
        }
#if defined(RUVIA_ENABLE_HTTP3)
        state.connections_.prepare_listener(slot, http3_slot, definition, external, std::move(candidate.sessions_[worker_index][definition_index]), directory_.get());
#else
        state.connections_.prepare_listener(slot, http3_slot, definition, external, std::move(candidate.sessions_[worker_index][definition_index]));
#endif
        definition.inherited_sockets_.reset();
        state.services_[slot] = {std::move(definition), external, true, http3_slot};
    }

    void open_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot) const noexcept {
        auto& state = *workers_[worker_index];
        if (!state.closing_.load(std::memory_order_acquire) && slot < state.services_.size() && state.services_[slot].active_) {
            state.connections_.open_listener(slot);
            state.services_[slot].published_ = true;
            state.started_ = true;
        }
    }

    void discard_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt) const noexcept {
        auto& state = *workers_[worker_index];
        state.connections_.discard_listener(slot, std::move(receipt));
        if (slot < state.services_.size()) {
            state.services_[slot] = {};
        }
    }

    void commit_addition(empty_pin, listener_candidate& candidate, const listener_addition_slots& slots, std::vector<std::shared_ptr<inherited_listener_sockets>>& released_sockets) {
        require_running();
        released_sockets.reserve(candidate.definitions_.size());
        group_listeners_.reserve(group_listeners_.size() + candidate.definitions_.size());
        for (std::size_t index = 0; index != candidate.definitions_.size(); ++index) {
            released_sockets.push_back(std::move(candidate.definitions_[index].inherited_sockets_));
            group_listeners_.push_back({std::move(candidate.definitions_[index]), slots.first_slot_ + index, slots.external_, true});
        }
    }

    [[nodiscard]] const http_server_listener_definition& addition_definition(const listener_candidate& candidate, std::size_t index) const noexcept {
        return candidate.definitions_[index];
    }

    [[nodiscard]] std::size_t addition_definition_count(const listener_candidate& candidate) const noexcept {
        return candidate.definitions_.size();
    }
    task<void> build_callbacks(worker_ref caller) {
        if (!callbacks_factory_) {
            co_return;
        }
        std::optional<std::uint32_t> presence;
        std::exception_ptr failure;
        try {
            for (const auto& worker : workers_) {
                co_await control(caller, worker, [this, &presence](http_server_state& state) {
                    state.callbacks_ = callbacks_factory_(state.worker_);
                    const auto current_presence = callbacks_presence(state.callbacks_);
                    if (!presence) {
                        presence = current_presence;
                        listener_validation_.connection_ = static_cast<bool>(state.callbacks_.connection_);
                        listener_validation_.request_stream_ = static_cast<bool>(state.callbacks_.request_stream_);
                        observe_client_hello_ = static_cast<bool>(state.callbacks_.tls_client_hello_);
                    } else if (*presence != current_presence) {
                        throw std::invalid_argument("HTTP server group callbacks must have identical presence");
                    }
                    state.options_.use_callbacks(state.callbacks_);
                });
            }
        } catch (...) {
            failure = std::current_exception();
        }
        callbacks_factory_ = {};
        if (failure) {
            close();
            co_await join_closed(caller);
            if (const auto fatal = observe_failure()) {
                std::rethrow_exception(fatal);
            }
            std::rethrow_exception(failure);
        }
    }
    template <typename function_type>
    static task<void> control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function) {
        return run_posted_control(
            std::move(caller), [worker](auto command) {
            return worker->mark_worker_touched() && worker->loop_.defer_cleanup(std::move(command));
        }, [worker, function = std::move(function)](const auto& receipt) mutable {
            try {
                worker->require_open();
                http_server_state::activity active(*worker);
                function(*worker);
                receipt.complete();
            } catch (...) {
                receipt.complete(std::current_exception());
            }
        }, "HTTP server group worker has retired");
    }
    template <typename function_type>
    static task<void> async_control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function) {
        return run_posted_control(
            std::move(caller), [worker](auto command) {
            return worker->mark_worker_touched() && worker->loop_.defer_cleanup(std::move(command));
        }, [worker, function = std::move(function)](const auto& receipt) mutable {
            try {
                worker->require_open();
                // Keep the callable address-stable until the task and
                // its completion callback have both been reclaimed.
                auto operation = std::make_shared<function_type>(std::move(function));
                auto finish = receipt;
                ++worker->controls_;
                try {
                    ruvia::async_start((*operation)(worker), asio::bind_executor(asio_executor(worker->loop_), std::move(finish).bind([worker, operation](const auto& done, std::exception_ptr failure) {
                        --worker->controls_;
                        worker->changed_.notify();
                        done.complete(failure);
                    })));
                } catch (...) {
                    --worker->controls_;
                    worker->changed_.notify();
                    throw;
                }
            } catch (...) {
                receipt.complete(std::current_exception());
            }
        }, "HTTP server group worker has retired");
    }
    static task<void> open_prepared(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t first) {
        runtime_control_completion completion(caller);
        std::vector<move_only_function<void()>> commands;
        commands.reserve(self->workers_.size());
        for (const auto& worker : self->workers_) {
            commands.emplace_back(completion.make_command([worker, first](const auto& receipt) noexcept {
                if (!worker->closing_.load(std::memory_order_acquire)) {
                    for (auto index = first; index != worker->services_.size(); ++index) {
                        if (worker->services_[index].active_) {
                            worker->connections_.open_listener(index);
                            worker->services_[index].published_ = true;
                        }
                    }
                    worker->started_ = true;
                }
                receipt.complete();
            }));
        }
#if defined(_WIN32)
        runtime_control_completion accepting_completion(caller);
        move_only_function<void()> accepting(accepting_completion.make_command([self, first](const auto& receipt) noexcept {
            const auto& services = self->workers_.front()->services_;
            for (auto index = first; index != services.size(); ++index) {
                if (services[index].active_ && !services[index].external_) {
                    self->acceptor_->open_listener(index);
                }
            }
            receipt.complete();
        }));
#endif
        self->require_open();
        bool posted = true;
        std::exception_ptr failure;
        try {
            for (std::size_t index = 0; index != commands.size() && posted; ++index) {
                posted = self->workers_[index]->mark_worker_touched() && self->workers_[index]->loop_.defer_cleanup(std::move(commands[index]));
            }
        } catch (...) {
            failure = std::current_exception();
        }
        commands.clear();
        co_await completion.wait();
        (void)completion.failure();
        if (failure) {
            std::rethrow_exception(failure);
        }
        if (!posted) {
            throw std::logic_error("HTTP server group worker has retired");
        }
        self->require_open();
#if defined(_WIN32)
        posted = self->acceptor_->post_control(std::move(accepting));
        accepting = nullptr;
        co_await accepting_completion.wait();
        (void)accepting_completion.failure();
        if (!posted) {
            throw std::logic_error("HTTP server acceptor is stopping");
        }
#endif
        self->require_open();
    }
    static task<void> start_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller) {
        auto lease = co_await self->gate_.acquire(caller);
        self->require_open();
        std::vector<std::shared_ptr<owned_listen_configs>> inputs;
        std::optional<std::vector<http_client_ip_extractor>> trusted_proxies;
        {
            std::lock_guard lock(self->config_mutex_);
            if (self->startup_requested_) {
                throw std::logic_error("HTTP server group can only start once");
            }
            self->startup_requested_ = true;
            inputs.swap(self->staged_);
            trusted_proxies.swap(self->staged_trusted_proxies_);
        }
        co_await self->build_callbacks(caller);
        std::exception_ptr failure;
        try {
            auto existing = std::make_shared<listener_candidate>();
            co_await control(caller, self->workers_.front(), [existing](http_server_state& state) {
                for (const auto& entry : state.services_) {
                    existing->definitions_.push_back(entry.definition_.clone());
                }
            });
            const auto first = existing->definitions_.size();
            const auto validation = self->listener_validation_;
            const bool blocking = needs_tls_preparation(inputs, existing->definitions_);
            auto prepare_fn = [inputs = std::move(inputs), existing, validation, origin = self->key_origin_, observe_client_hello = self->observe_client_hello_]() mutable {
                definitions loaded;
                for (const auto& input : inputs) {
                    append_listener_definitions(loaded, *input, false, validation, origin);
                }
                ensure_new_listener_endpoints(existing->definitions_, loaded);
                for (auto& definition : loaded) {
                    existing->definitions_.push_back(std::move(definition));
                }
                existing->sessions_ = prepare_listener_sessions(existing->definitions_, validation.worker_count_, observe_client_hello);
            };
            require_caller_accepting(caller);
            if (blocking) {
                co_await run_listener_control_blocking(caller, std::move(prepare_fn));
            } else {
                prepare_fn();
            }
            self->require_open();
            auto added = std::make_shared<definitions>();
            for (auto index = first; index != existing->definitions_.size(); ++index) {
                added->push_back(existing->definitions_[index].clone());
            }
            for (std::size_t index = 0; index != self->workers_.size(); ++index) {
                co_await control(caller, self->workers_[index], [added, &trusted_proxies, index](http_server_state& state) {
                    if (trusted_proxies) {
                        state.options_.trusted_proxies_ = std::move((*trusted_proxies)[index]);
                    }
                    state.append(*added, false);
                });
            }
            self->group_listeners_.reserve(existing->definitions_.size());
            for (auto index = first; index != existing->definitions_.size(); ++index) {
                if (existing->definitions_[index].http3_.has_value()) {
                    ++self->http3_slot_count_;
                }
                auto stored = existing->definitions_[index].clone();
                stored.inherited_sockets_.reset();
                self->group_listeners_.push_back({std::move(stored), index, false, true});
            }
            self->listener_slots_ = existing->definitions_.size();
#if defined(_WIN32)
            self->require_open();
            co_await self->acceptor_->start(caller);
            co_await self->acceptor_->serve(caller);
#endif
            // Every owner prepares, but none admits before the final prepare.
            for (std::size_t index = 0; index != self->workers_.size(); ++index) {
                co_await async_control(caller, self->workers_[index], [prepared = std::move(existing->sessions_[index])](auto worker) mutable {
                    return http_server_state::prepare_start_owned(std::move(worker), std::move(prepared));
                });
            }
            if (!caller.accepting()) {
                throw std::logic_error("HTTP server caller is stopping");
            }
            self->require_open();
            co_await open_prepared(self, caller, 0);
            self->require_open();
            self->started_ = true;
        } catch (...) {
            failure = std::current_exception();
        }
        if (failure) {
            self->close();
            co_await self->join_closed(caller);
            if (const auto fatal = self->observe_failure()) {
                std::rethrow_exception(fatal);
            }
            std::rethrow_exception(failure);
        }
    }
    static task<void> add_connection_service_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, owned_listen_configs input) {
        auto lease = co_await self->gate_.acquire(caller);
        self->require_open();
        if (self->started_) {
            co_await run_add_locked(*self, std::move(caller), std::move(input), true, {});
            co_return;
        }
        co_await self->build_callbacks(caller);
        auto candidate = co_await self->prepare_addition_candidate({}, caller, std::move(input), true);
        self->require_open();
        self->validate_new_group_listeners(candidate.definitions_);
        auto staged = std::make_shared<std::vector<std::vector<http_server_state::service>>>();
        staged->reserve(self->workers_.size());
        for (std::size_t worker = 0; worker != self->workers_.size(); ++worker) {
            auto& entries = staged->emplace_back();
            entries.reserve(candidate.definitions_.size());
            for (const auto& definition : candidate.definitions_) {
                entries.push_back({definition.clone(), true, true, std::nullopt});
            }
        }
        const auto first = self->listener_slots_;
        if (!caller.accepting()) {
            throw std::logic_error("HTTP server caller is stopping");
        }
        std::exception_ptr failure;
        try {
            for (std::size_t index = 0; index != self->workers_.size(); ++index) {
                co_await control(caller, self->workers_[index], [staged, index](http_server_state& state) {
                    state.services_.reserve(state.services_.size() + (*staged)[index].size());
                    for (auto& entry : (*staged)[index]) {
                        state.services_.push_back(std::move(entry));
                    }
                });
            }
        } catch (...) {
            failure = std::current_exception();
        }
        if (failure) {
            self->close();
            co_await self->join_closed(caller);
            std::rethrow_exception(failure);
        }
        self->group_listeners_.reserve(self->group_listeners_.size() + candidate.definitions_.size());
        for (std::size_t index = 0; index != candidate.definitions_.size(); ++index) {
            self->group_listeners_.push_back({std::move(candidate.definitions_[index]), first + index, true, true});
        }
        self->listener_slots_ += candidate.definitions_.size();
    }
    static task<void> adopt_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options) {
        auto lease = co_await self->gate_.acquire(caller);
        self->require_running();
        if (index >= self->workers_.size()) {
            throw std::out_of_range("HTTP server group worker index");
        }
        co_await control(caller, self->workers_[index], [&socket, &endpoint, &options](http_server_state& state) {
            state.adopt(endpoint.view(), std::exchange(socket.socket_, invalid_native_socket), options.view());
        });
    }
    static task<void> shutdown_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller) {
        self->close();
        auto lease = co_await self->gate_.acquire(caller);
        co_await self->join_closed(caller);
        if (const auto failure = self->observe_failure()) {
            std::rethrow_exception(failure);
        }
    }
    task<void> join_closed(worker_ref caller) {
        runtime_control_completion completion(caller);
        std::exception_ptr registration_failure;
        try {
            for (const auto& worker : workers_) {
                worker->subscribe_closed(completion.make_receipt());
            }
        } catch (...) {
            registration_failure = std::current_exception();
        }
        co_await completion.wait();
        (void)completion.failure();
        if (registration_failure) {
            std::rethrow_exception(registration_failure);
        }
        // An explicitly joined cold host may never have consumed its factory.
        callbacks_factory_ = {};
        for (const auto& worker : workers_) {
            for (auto& entry : worker->services_) {
                entry.definition_.inherited_sockets_.reset();
            }
        }
#if defined(RUVIA_ENABLE_HTTP3) && !defined(_WIN32)
        const auto http3_slots = (std::max)(http3_slot_count_, workers_.front()->http3_slots_);
        for (std::size_t index = 0; index != http3_slots; ++index) {
            directory_->close_unclaimed_listener_sockets(index);
        }
#endif
        std::vector<std::shared_ptr<owned_listen_configs>> staged;
        std::optional<std::vector<http_client_ip_extractor>> staged_proxies;
        {
            std::lock_guard lock(config_mutex_);
            staged.swap(staged_);
            staged_proxies.swap(staged_trusted_proxies_);
        }
    }
    std::exception_ptr observe_failure() noexcept {
        std::exception_ptr failure;
        {
            std::lock_guard lock(failure_mutex_);
            if (!failure_observed_) {
                failure = failure_;
            }
            failure_observed_ = true;
        }
        for (const auto& worker : workers_) {
            std::exception_ptr unobserved;
            {
                std::lock_guard lock(worker->failure_mutex_);
                if (!worker->failure_observed_) {
                    unobserved = worker->failure_;
                }
                worker->failure_observed_ = true;
            }
            if (!unobserved) {
                continue;
            }
            if (!failure) {
                failure = std::move(unobserved);
            } else if (!equivalent_failures(unobserved, failure)) {
                report_unhandled_failure("HTTP server", std::move(unobserved));
            }
        }
        return failure;
    }
    [[nodiscard]] bool is_open() const noexcept {
        if (closing_.load(std::memory_order_acquire)) {
            return false;
        }
        for (const auto& worker : workers_) {
            if (!worker->loop_.valid() || !worker->loop_.worker().accepting()) {
                return false;
            }
        }
        return true;
    }
    void require_open() const {
        if (closing_.load(std::memory_order_acquire)) {
            throw std::logic_error("HTTP server group is closing");
        }
        for (const auto& worker : workers_) {
            if (!worker->loop_.valid() || !worker->loop_.worker().accepting()) {
                throw std::logic_error("HTTP server group worker is stopping");
            }
        }
    }
    void require_running() const {
        require_open();
        if (!started_) {
            throw std::logic_error("HTTP server group is not started");
        }
    }
    std::vector<std::shared_ptr<http_server_state>> workers_;
    http_server_callbacks_factory callbacks_factory_;
#if defined(RUVIA_ENABLE_HTTP3)
    std::shared_ptr<http3_worker_directory> directory_;
#endif
#if defined(_WIN32)
    std::unique_ptr<windows_acceptor> acceptor_;
    std::atomic<std::size_t> retiring_members_;
#endif
    runtime_control_gate gate_;
    std::mutex config_mutex_;
    std::vector<std::shared_ptr<owned_listen_configs>> staged_;
    std::optional<std::vector<http_client_ip_extractor>> staged_trusted_proxies_;
    bool startup_requested_{};
    std::atomic<bool> closing_{};
    std::mutex failure_mutex_;
    std::exception_ptr failure_;
    bool failure_observed_{};
    bool started_{};
    listener_validation_options listener_validation_;
    bool observe_client_hello_{};
    const std::chrono::steady_clock::time_point key_origin_{std::chrono::steady_clock::now()};
    std::vector<group_listener_entry> group_listeners_;
    std::size_t listener_slots_{};
    std::size_t http3_slot_count_{};
};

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

namespace {

void close_server_group(const std::weak_ptr<http_server_group_state>& group) noexcept {
    if (const auto owner = group.lock()) {
        owner->close();
    }
}
void fail_server_group(const std::weak_ptr<http_server_group_state>& group, const std::exception_ptr& failure) noexcept {
    if (const auto owner = group.lock()) {
        owner->record_failure(failure);
    }
}

}  // namespace

}  // namespace ruvia::detail

namespace ruvia {

namespace {
// The one add chain of every host: inputs are owned before the cold task
// exists, so a dropped task still closes inherited sockets and cleanses secrets.
template <typename backend_type>
task<prepared_listener> prepare_owned(backend_type& backend, worker_ref caller, detail::owned_listen_configs input) {
    auto transaction = detail::prepared_listener_access::make(caller);
    return detail::prepared_listener_access::launch(transaction, backend.add(std::move(caller), std::move(input), transaction));
}

// The single host's callbacks are built once, for its one member.
http_server_callbacks_factory single_callbacks(http_server_callbacks callbacks) {
    return [callbacks = std::move(callbacks)](const worker_ref&) mutable {
        return std::move(callbacks);
    };
}
}  // namespace

http_server::http_server(event_loop_ref loop, http_server_callbacks callbacks, server_config config) :
    state_(std::make_shared<detail::http_server_group_state>(std::span<const event_loop_ref>(&loop, 1), single_callbacks(std::move(callbacks)), config)) {
    state_->bind_stop();
}
http_server::~http_server() {
    state_->close();
}
http_server& http_server::append_listener(listen_config config) & {
    const auto state = state_;
    state->stage(std::ref(config), detail::listener_stage::append);
    return *this;
}
http_server& http_server::set_listeners(argument_list<listen_config> configs) & {
    const auto state = state_;
    state->stage(configs.span(), detail::listener_stage::replace);
    return *this;
}
http_server& http_server::clear_listeners() & {
    const auto state = state_;
    state->clear_staged();
    return *this;
}
task<prepared_listener> http_server::prepare_listeners(argument_list<listen_config> configs) & {
    auto input = state_->own_listener_configs(configs.span());
    return prepare_owned(*state_, worker(), std::move(input));
}
task<void> http_server::add_listener(listen_config config) & {
    auto input = state_->own_listener_configs(std::ref(config));
    return detail::prepared_listener_access::add(prepare_owned(*state_, worker(), std::move(input)));
}
task<void> http_server::add_connection_service(listen_config config) & {
    const auto state = state_;
    auto input = state->own_listener_configs(std::ref(config));
    return state->add_connection_service(worker(), std::move(input));
}
void http_server::adopt(const listener_endpoint& service, native_socket socket, adopt_options options) & {
    state_->member().adopt(service, socket, options);
}
task<bool> http_server::close_connection(std::uint64_t id) & {
    return state_->close_connection(worker(), id);
}
http_server& http_server::set_trusted_proxies(trusted_proxy_config config) & {
    state_->trusted_proxies(std::move(config));
    return *this;
}
http_server& http_server::clear_trusted_proxies() & {
    state_->clear_trusted_proxies();
    return *this;
}
task<void> http_server::start() & {
    const auto state = state_;
    return state->start(worker());
}
task<void> http_server::remove_listener(const listener_endpoint& endpoint, listener_remove_options options) & {
    return state_->remove(worker(), detail::listener_target(endpoint), options);
}
task<void> http_server::wait_connections_closed(const listener_endpoint& endpoint, operation_options options) & {
    return state_->wait_connections(worker(), detail::listener_target(endpoint), std::move(options));
}
task<void> http_server::replace_tls_identities(const listener_endpoint& endpoint, tls_config config) & {
    detail::owned_tls_config input(std::move(config));
    return state_->replace_tls(worker(), detail::listener_target(endpoint), std::move(input));
}
#ifndef _WIN32
task<listener_sockets> http_server::duplicate_listener_sockets(const listener_endpoint& endpoint) const& {
    return state_->duplicate(worker(), detail::listener_target(endpoint));
}
#endif
void http_server::request_stop() & noexcept {
    state_->close();
}
task<void> http_server::shutdown() & {
    const auto state = state_;
    return state->shutdown(worker());
}
http_server_stats http_server::stats() const {
    return state_->stats();
}
const worker_ref& http_server::worker() const& noexcept {
    return state_->member().worker();
}

listener_controls::listener_controls(std::shared_ptr<detail::listener_backend> backend) noexcept :
    backend_(std::move(backend)) {}
listener_controls::~listener_controls() = default;
task<prepared_listener> listener_controls::prepare_listeners(worker_ref caller, argument_list<listen_config> configs) & {
    auto input = backend_->own(configs.span());
    return prepare_owned(*backend_, std::move(caller), std::move(input));
}
task<void> listener_controls::add_listener(worker_ref caller, listen_config config) & {
    auto input = backend_->own(std::ref(config));
    return detail::prepared_listener_access::add(prepare_owned(*backend_, std::move(caller), std::move(input)));
}
task<void> listener_controls::remove_listener(worker_ref caller, const listener_endpoint& endpoint, listener_remove_options options) & {
    return backend_->remove(std::move(caller), detail::listener_target(endpoint), options);
}
task<void> listener_controls::wait_connections_closed(worker_ref caller, const listener_endpoint& endpoint, operation_options options) & {
    return backend_->wait_connections(std::move(caller), detail::listener_target(endpoint), std::move(options));
}
task<void> listener_controls::replace_tls_identities(worker_ref caller, const listener_endpoint& endpoint, tls_config config) & {
    detail::owned_tls_config input(std::move(config));
    return backend_->replace_tls(std::move(caller), detail::listener_target(endpoint), std::move(input));
}
task<bool> listener_controls::close_connection(worker_ref caller, std::uint64_t connection_id) & {
    return backend_->close_connection(std::move(caller), connection_id);
}
#ifndef _WIN32
task<listener_sockets> listener_controls::duplicate_listener_sockets(worker_ref caller, const listener_endpoint& endpoint) const& {
    return backend_->duplicate(std::move(caller), detail::listener_target(endpoint));
}
#endif
http_server_stats listener_controls::stats() const {
    return backend_->stats();
}

http_server_group::http_server_group(argument_list<event_loop_ref> loops, http_server_callbacks_factory callbacks, server_config config) :
    http_server_group(std::make_shared<detail::http_server_group_state>(loops.span(), std::move(callbacks), config)) {}
http_server_group::http_server_group(std::shared_ptr<detail::http_server_group_state> state) :
    listener_controls(detail::http_server_group_state::make_listener_backend(state)),
    state_(std::move(state)) {
    state_->bind_stop();
}
http_server_group::~http_server_group() {
    state_->close();
}
http_server_group& http_server_group::append_listener(listen_config config) & {
    const auto state = state_;
    state->stage(std::ref(config), detail::listener_stage::append);
    return *this;
}
http_server_group& http_server_group::set_listeners(argument_list<listen_config> configs) & {
    const auto state = state_;
    state->stage(configs.span(), detail::listener_stage::replace);
    return *this;
}
http_server_group& http_server_group::clear_listeners() & {
    const auto state = state_;
    state->clear_staged();
    return *this;
}
task<void> http_server_group::add_connection_service(worker_ref caller, listen_config config) & {
    const auto state = state_;
    auto input = state->own_listener_configs(std::ref(config));
    return state->add_connection_service(std::move(caller), std::move(input));
}
http_server_group& http_server_group::set_trusted_proxies(trusted_proxy_config config) & {
    state_->trusted_proxies(std::move(config));
    return *this;
}
http_server_group& http_server_group::clear_trusted_proxies() & {
    state_->clear_trusted_proxies();
    return *this;
}
task<void> http_server_group::start(worker_ref caller) & {
    const auto state = state_;
    return state->start(std::move(caller));
}
task<void> http_server_group::adopt(worker_ref caller, std::size_t index, const listener_endpoint& endpoint, native_socket socket, adopt_options options) & {
    const auto state = state_;
    detail::socket_owner owner(socket);
    return state->adopt(std::move(caller), index, detail::owned_endpoint(endpoint), std::move(owner), detail::owned_adopt_options(options));
}
void http_server_group::request_stop() & noexcept {
    state_->close();
}
task<void> http_server_group::shutdown(worker_ref caller) & {
    const auto state = state_;
    return state->shutdown(std::move(caller));
}
std::size_t http_server_group::worker_count() const noexcept {
    return state_->worker_count();
}
const worker_ref& http_server_group::worker(std::size_t index) const& {
    return state_->worker(index);
}

}  // namespace ruvia
