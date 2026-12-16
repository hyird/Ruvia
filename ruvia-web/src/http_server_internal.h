#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <asio/ip/tcp.hpp>

#include "response_coding_policy.h"
#include "runtime_control.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "server_listener.h"
#include "server_listener_backend.h"
#include "server_options.h"
#include "worker_capabilities.h"
#include "worker_connections.h"

#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "windows_acceptor.h"
#endif

// Internal declarations shared by the standalone HTTP server translation units:
//   - http_server_worker.cpp: http_server_state single-worker runtime
//   - http_server_group.cpp: http_server_group_state multi-worker coordinator
//     and server_listener_backend adapter
//   - http_server.cpp: public standalone_host_configuration, http_server,
//     listener_controls, and http_server_group facades
namespace ruvia::detail {

struct owned_endpoint final {
    std::string address_;
    port_number port_;
    explicit owned_endpoint(const listener_endpoint& endpoint) :
        address_(endpoint.address_.view()),
        port_(endpoint.port_) {}
    [[nodiscard]] listener_endpoint view() const {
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
    socket_owner& operator=(const socket_owner&) = delete;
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
    [[nodiscard]] adopt_options view() const noexcept {
        return {.prefix_ = prefix_, .remote_ = remote_};
    }
};

using http_server_listener_definitions = std::vector<http_server_listener_definition>;
using http_server_listener_sessions = std::vector<prepared_http_server_session>;

struct http_server_listener_candidate final {
    http_server_listener_definitions definitions_{};
    std::vector<http_server_listener_sessions> sessions_;
};

// Posts one receipt-completing command and joins it. Every closure owns its
// receipt, including a spawned coroutine callback; a failed post is joined as
// well, before any borrowed command state dies.
template <typename post_type, typename command_type>
[[nodiscard]] task<void> run_posted_control(worker_ref caller, post_type post, command_type command, const char* stopped_message) {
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

class http_server_group_state;

void close_server_group(const std::weak_ptr<http_server_group_state>& group) noexcept;
void fail_server_group(const std::weak_ptr<http_server_group_state>& group, const std::exception_ptr& failure) noexcept;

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
    );
    ~http_server_state();

    void bind_stop();
    void adopt(const listener_endpoint& endpoint, native_socket socket, adopt_options options);
    [[nodiscard]] bool close_connection(std::uint64_t id);
    [[nodiscard]] bool mark_worker_touched() noexcept;
    void request_close(const std::shared_ptr<http_server_group_state>& group) noexcept;
    [[nodiscard]] http_server_stats stats() const;
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class http_server_group_state;

    [[nodiscard]] static event_loop_ref require_loop(event_loop_ref loop);
    void require_current() const;
    void require_open() const;
    void require_running() const;
    [[nodiscard]] std::size_t find(const asio::ip::tcp::endpoint& target) const;
    static void fail(void* target, const std::exception_ptr& error) noexcept;
    void validate_new(const http_server_listener_definitions& definitions_value) const;
    void append(const http_server_listener_definitions& definitions_value, bool external);
#if defined(_WIN32)
    template <typename callable_type>
    [[nodiscard]] static task<void> on_acceptor(std::shared_ptr<http_server_state> self, callable_type callable);
#endif
    void prepare_local_service(std::size_t index, prepared_http_server_session session);
    [[nodiscard]] static task<void> prepare_start_owned(std::shared_ptr<http_server_state> self, http_server_listener_sessions prepared);
    [[nodiscard]] static task<void> close_on_loop_stop(std::weak_ptr<http_server_state> owner);
    void finish_closed() noexcept;
    void subscribe_closed(runtime_control_completion::receipt receipt);
    void begin_close(std::shared_ptr<http_server_group_state> group) noexcept;
    [[nodiscard]] task<void> cleanup(http_server_group_state& group);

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
    http_server_group_state(std::span<const event_loop_ref> loops, http_server_callbacks_factory callbacks, server_config config);

    void bind_stop();
    void stage(listen_config_source source, listener_stage operation);
    [[nodiscard]] owned_listen_configs own_listener_configs(listen_config_source source);
    void clear_staged();
    void clear_trusted_proxies();
    void trusted_proxies(trusted_proxy_config config);
    [[nodiscard]] task<void> start(worker_ref caller);
    [[nodiscard]] task<void> add_connection_service(worker_ref caller, owned_listen_configs input);
    [[nodiscard]] task<void> adopt(worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options);
    [[nodiscard]] task<void> shutdown(worker_ref caller);
    void record_failure(const std::exception_ptr& failure) noexcept;
    void close() noexcept;
    [[nodiscard]] std::size_t worker_count() const noexcept;
    [[nodiscard]] const worker_ref& worker(std::size_t index) const;
    // The single-loop host borrows its sole member for owner-local adoption
    // and worker identity. Awaited controls share the group coordination chain.
    [[nodiscard]] http_server_state& member() const noexcept;

    // Out-of-line entry points keep all server_listener_backend template
    // instantiations inside http_server_group.cpp.
    [[nodiscard]] static std::shared_ptr<listener_backend> make_listener_backend(std::shared_ptr<http_server_group_state> target);
    [[nodiscard]] task<void> add(worker_ref caller, owned_listen_configs input, std::shared_ptr<prepared_listener_state> transaction);
    [[nodiscard]] task<void> remove(worker_ref caller, asio::ip::tcp::endpoint target, listener_remove_options options);
    [[nodiscard]] task<void> wait_connections(worker_ref caller, asio::ip::tcp::endpoint target, operation_options options);
    [[nodiscard]] task<void> replace_tls(worker_ref caller, asio::ip::tcp::endpoint target, owned_tls_config config);
    [[nodiscard]] task<bool> close_connection(worker_ref caller, std::uint64_t connection_id);
#if !defined(_WIN32)
    [[nodiscard]] task<listener_sockets> duplicate(worker_ref caller, asio::ip::tcp::endpoint target);
#endif
    [[nodiscard]] http_server_stats stats() const;

private:
    friend class http_server_state;
    friend class server_listener_backend<http_server_group_state>;

    [[nodiscard]] bool owns_staged_listener_socket(native_socket socket) const noexcept;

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

    [[nodiscard]] std::shared_ptr<http_server_group_state> pin_backend() const noexcept;
    [[nodiscard]] runtime_control_gate& control_gate() noexcept;
    [[nodiscard]] empty_pin pin_running_runtime(const char*) const;
    [[nodiscard]] empty_pin try_pin_stats_runtime() const noexcept;
    [[nodiscard]] http_server_stats worker_stats(empty_pin, std::size_t worker_index) const;
    void append_host_stats(empty_pin, http_server_stats& total) const;
    [[nodiscard]] std::size_t backend_worker_count(empty_pin) const noexcept;
    [[nodiscard]] bool backend_running(empty_pin) const noexcept;
    [[nodiscard]] bool post_worker_control(empty_pin, std::size_t worker_index, move_only_function<void()> command) const;
    [[nodiscard]] stop_token backend_stop_token(empty_pin) const noexcept;
#if defined(_WIN32)
    [[nodiscard]] windows_acceptor* backend_acceptor(empty_pin) const noexcept;
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    [[nodiscard]] http3_worker_directory* backend_http3_directory(empty_pin) const noexcept;
#endif
    void validate_new_group_listeners(const http_server_listener_definitions& definitions_value) const;
    [[nodiscard]] std::size_t find_group_listener(const asio::ip::tcp::endpoint& target) const;
    void collect_connection_waiters(empty_pin, const asio::ip::tcp::endpoint& target, std::vector<std::shared_ptr<connection_count>>& counts, std::vector<stop_token>& stops) const;
    [[nodiscard]] bool close_worker_connection(empty_pin, std::size_t worker_index, std::uint64_t id) const;
    [[nodiscard]] listener_slot_info resolve_listener_slot(empty_pin, const asio::ip::tcp::endpoint& target) const;
    [[nodiscard]] std::size_t validate_replace_tls(empty_pin, const asio::ip::tcp::endpoint& target, const tls_config& config) const;
    void adopt_worker_tls(empty_pin, std::size_t worker_index, std::size_t slot, const std::shared_ptr<const http_server_tls_identities>& identities) const;
    void commit_replace_tls(empty_pin, const asio::ip::tcp::endpoint& target, std::shared_ptr<const http_server_tls_identities> identities, std::shared_ptr<const http_server_tls_identities>& retired);
    void remove_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt, listener_remove_options options) const;
    void commit_remove_listener(empty_pin, const asio::ip::tcp::endpoint& target, std::size_t, std::optional<http_server_listener_definition>& retired);
#if !defined(_WIN32)
    [[nodiscard]] listener_socket_duplicates duplicate_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot) const;
#endif
    [[nodiscard]] task<http_server_listener_candidate> prepare_addition_candidate(empty_pin, worker_ref caller, owned_listen_configs input, bool external);
    [[nodiscard]] task<listener_addition_slots> allocate_addition_slots(empty_pin, worker_ref caller, http_server_listener_candidate& candidate, bool external);
    void prepare_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::optional<std::size_t> http3_slot, http_server_listener_candidate& candidate, std::size_t definition_index, bool external) const;
    void open_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot) const noexcept;
    void discard_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt) const noexcept;
    [[nodiscard]] bool commit_addition(empty_pin pin, http_server_listener_candidate& candidate, const listener_addition_slots& slots) noexcept;
    [[nodiscard]] const http_server_listener_definition& addition_definition(const http_server_listener_candidate& candidate, std::size_t index) const noexcept;
    [[nodiscard]] std::size_t addition_definition_count(const http_server_listener_candidate& candidate) const noexcept;

    [[nodiscard]] task<void> build_callbacks(worker_ref caller);
    template <typename function_type>
    [[nodiscard]] static task<void> control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function);
    template <typename function_type>
    [[nodiscard]] static task<void> async_control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function);
    [[nodiscard]] static task<void> open_prepared(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t first);
    [[nodiscard]] static task<void> start_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller);
    [[nodiscard]] static task<void> add_connection_service_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, owned_listen_configs input);
    [[nodiscard]] static task<void> adopt_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options);
    [[nodiscard]] static task<void> shutdown_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller);
    [[nodiscard]] task<void> join_closed(worker_ref caller);
    [[nodiscard]] std::exception_ptr observe_failure() noexcept;
    [[nodiscard]] const char* closed_reason() const noexcept;
    void require_open() const;
    void require_running() const;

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
    std::vector<std::unique_ptr<owned_listen_configs>> staged_;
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

}  // namespace ruvia::detail
