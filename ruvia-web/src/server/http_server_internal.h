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

#include "capability/worker_capabilities.h"
#include "context/response_coding_policy.h"
#include "file/static_root_index.h"
#include "file/static_root_publisher.h"
#include "host/runtime_control.h"
#include "routing/route_table.h"
#include "ruvia/env.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_server.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "server/connection/worker_connections.h"
#include "server/listener/server_listener.h"
#include "server/listener/server_listener_backend.h"
#include "server/server_options.h"
#include "transport/inbound_buffer.h"

#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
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

struct worker_start_payload final {
    std::shared_ptr<const compiled_route_plan> route_plan_;
    bool multi_worker_{false};
    worker_capability_definitions capabilities_{};
    const env* env_{nullptr};
    std::optional<rate_limit_config> rate_limit_{};
    std::shared_ptr<standalone_document_root_publisher_state> document_root_{};
};

class http_server_state final : public std::enable_shared_from_this<http_server_state> {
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
    http_server_state(worker_ref worker, const server_config& config, std::size_t index, std::size_t count
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        std::shared_ptr<http3_worker_directory> directory = {}
#endif
    );
    ~http_server_state();

    void bind_stop();
    void adopt(const listener_endpoint& endpoint, native_socket socket, adopt_options options);
    [[nodiscard]] bool mark_worker_touched() noexcept;
    void request_close(const std::shared_ptr<http_server_group_state>& group) noexcept;
    [[nodiscard]] http_server_stats stats() const;
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class http_server_group_state;

    [[nodiscard]] static worker_ref require_worker(worker_ref worker);
    void require_current() const;
    void require_open() const;
    void require_running() const;
    static void fail(void* target, const std::exception_ptr& error) noexcept;
    [[nodiscard]] document_root_binding bind_document_root();
    [[nodiscard]] static document_root_binding bind_document_root_thunk(void* target);
    [[nodiscard]] static task<void> prepare_start_owned(std::shared_ptr<http_server_state> self, std::span<const listener_entry> entries, http_server_listener_sessions prepared, worker_start_payload payload);
    [[nodiscard]] static task<void> close_on_loop_stop(std::weak_ptr<http_server_state> owner);
    void finish_closed() noexcept;
    void subscribe_closed(runtime_control_completion::receipt receipt);
    void begin_close(std::shared_ptr<http_server_group_state> group) noexcept;
    [[nodiscard]] task<void> cleanup(http_server_group_state& group);

    worker_ref worker_;
    http_server_callbacks callbacks_;
    http_server_options options_;
    inbound_buffer_budget inbound_budget_;
    worker_codecs codecs_;
    stop_source stop_;
    stop_token token_{stop_.token()};
    http_server_worker_state phase_{http_server_worker_state::fresh};
    task_group tasks_;
    std::shared_ptr<const compiled_route_plan> route_plan_;
    controller_store controllers_;
    std::unique_ptr<route_table> routes_;
    std::shared_ptr<standalone_document_root_publisher_state> document_root_;
    std::uint64_t adopted_document_root_generation_{0};
    std::unique_ptr<document_root_generation> current_document_root_;
    std::vector<std::unique_ptr<document_root_generation>> retired_document_roots_;
    worker_capabilities capabilities_;
#if defined(RUVIA_ENABLE_HTTP3)
    std::shared_ptr<http3_worker_directory> directory_;
#endif
#if defined(_WIN32)
    windows_acceptor* acceptor_{};
#endif
    worker_connections connections_;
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
    // Published for all members before any stop callback is registered.
    std::weak_ptr<http_server_group_state> group_;
    // Guarded by closed_mutex_; retained until cleanup finishes on either path.
    worker_stop_registration stop_registration_;
};

class http_server_group_state final : public server_listener_backend<http_server_group_state>, public std::enable_shared_from_this<http_server_group_state> {
public:
    http_server_group_state(std::span<const worker_ref> workers, http_server_callbacks_factory callbacks, server_config config);

    void bind_stop();
    void stage(listen_config_source source, listener_stage operation);
    [[nodiscard]] owned_listen_configs own_listener_configs(listen_config_source source);
    void clear_staged();
    void edit_configuration(function_ref<void(app_configuration&)> edit);
    void require_stopped(const char* running_message) const;
    [[nodiscard]] worker_capability_catalog capabilities() const;
    [[nodiscard]] bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement);
    void register_routes(route_configurator configure);
    void clear_routes();
    void set_static_root(::ruvia::static_root_publisher publisher);
    void clear_static_root();
    void set_env(ruvia::env environment);
    [[nodiscard]] const ruvia::env& env() const noexcept;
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
    [[nodiscard]] http_server_stats stats() const;

private:
    friend class http_server_state;
    friend class server_listener_backend<http_server_group_state>;

    [[nodiscard]] bool owns_staged_listener_socket(native_socket socket) const noexcept;

    // The enclosing control already pins the entire one-shot group. Unlike
    // application, no run can be detached and replaced under this view.
    struct group_runtime_pin final {
        const http_server_group_state& group_;

        [[nodiscard]] std::size_t worker_count() const noexcept {
            return group_.workers_.size();
        }
        [[nodiscard]] http_server_stats worker_stats(std::size_t index) const {
            return group_.workers_[index]->stats();
        }
        [[nodiscard]] worker_connections& connections(std::size_t index) const noexcept {
            return group_.workers_[index]->connections_;
        }
        [[nodiscard]] bool post_worker_control(std::size_t index, move_only_function<void()> command) const;
        [[nodiscard]] stop_token worker_stop_token(std::size_t index) const noexcept {
            return group_.workers_[index]->token_;
        }
#if defined(_WIN32)
        [[nodiscard]] windows_acceptor& acceptor() const noexcept {
            return *group_.acceptor_;
        }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        [[nodiscard]] http3_worker_directory* http3_directory() const noexcept {
            return group_.directory_.get();
        }
#endif
    };

    [[nodiscard]] runtime_control_gate& control_gate() noexcept;
    [[nodiscard]] listener_catalog& catalog() noexcept {
        return listeners_;
    }
    [[nodiscard]] group_runtime_pin pin_running_runtime(const char*) const;
    [[nodiscard]] bool backend_running() const noexcept;
    [[nodiscard]] task<listener_candidate> prepare_addition_candidate(group_runtime_pin, worker_ref caller, owned_listen_configs input, bool external);

    [[nodiscard]] task<void> build_callbacks(worker_ref caller);
    template <typename function_type>
    [[nodiscard]] static task<void> control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function);
    [[nodiscard]] static task<void> prepare_worker(worker_ref caller, std::shared_ptr<http_server_state> worker, std::span<const listener_entry> entries, http_server_listener_sessions sessions, http_client_ip_extractor* proxies, worker_start_payload payload);
    [[nodiscard]] static task<void> open_prepared(std::shared_ptr<http_server_group_state> self, worker_ref caller);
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
    mutable std::mutex config_mutex_;
    std::vector<std::unique_ptr<owned_listen_configs>> staged_;
    std::optional<std::vector<http_client_ip_extractor>> staged_trusted_proxies_;
    app_configuration configuration_;
    worker_capability_catalog capability_extensions_;
    ruvia::env env_{};
    std::shared_ptr<standalone_document_root_publisher_state> document_root_;
    route_collection staged_routes_;
    std::shared_ptr<const compiled_route_plan> compiled_route_plan_;
    bool routes_configured_{};
    bool startup_requested_{};
    std::atomic<bool> closing_{};
    std::mutex failure_mutex_;
    std::exception_ptr failure_;
    bool failure_observed_{};
    bool started_{};
    listener_validation_options listener_validation_;
    bool observe_client_hello_{};
    const std::chrono::steady_clock::time_point key_origin_{std::chrono::steady_clock::now()};
    listener_catalog listeners_;
};

}  // namespace ruvia::detail
