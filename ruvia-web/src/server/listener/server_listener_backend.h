#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/ip/tcp.hpp>

#include "host/runtime_control.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_server.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/tls_config.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/worker_connections.h"
#include "server/listener/server_listener.h"
#include "transport/tls/tls_server.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

// Shared multi-worker runtime listener-control backend used by both
// application and http_server_group. Each host adapts only its lifecycle
// pinning, worker control posting and host-specific storage; all control
// rounds, two-phase prepare/open/rollback transactions, Windows acceptor
// coordination, HTTP/3 cleanup and stats aggregation share this one engine.
namespace ruvia::detail {

using listener_control_list = std::vector<move_only_function<void()>>;

// run_blocking can stop delivering before its callable finishes. A separate
// receipt joins actual execution and destruction so no accepted preparation or
// exception escapes the runtime control, even when its caller is stopping.
template <typename function_type>
[[nodiscard]] task<std::invoke_result_t<function_type&>> run_listener_control_blocking(worker_ref caller, function_type function) {
    using result_type = std::invoke_result_t<function_type&>;
    runtime_control_completion completion(caller);
    auto result = co_await run_blocking(caller, completion.make_command([function = std::move(function)](const auto& receipt) mutable -> result_type {
        try {
            if constexpr (std::is_void_v<result_type>) {
                function();
                receipt.complete();
                return;
            } else {
                auto prepared = function();
                receipt.complete();
                return prepared;
            }
        } catch (...) {
            receipt.complete(std::current_exception());
            throw;
        }
    }));
    co_await completion.wait();
    if (auto failure = completion.failure()) {
        std::rethrow_exception(failure);
    }
    if (!caller.accepting()) {
        throw std::logic_error("listener control caller is stopping");
    }
    if constexpr (std::is_void_v<result_type>) {
        (void)std::move(result).take_value();
        co_return;
    } else {
        co_return std::move(result).take_value();
    }
}

[[nodiscard]] inline std::exception_ptr listener_control_round_failure(const runtime_control_completion& completion, bool posted, std::size_t targets, const char* message, std::exception_ptr posting_failure = {}) noexcept {
    if (auto failure = completion.failure()) {
        return failure;
    }
    if (posting_failure) {
        return posting_failure;
    }
    if (!posted || completion.completed() != targets) {
        try {
            return std::make_exception_ptr(std::logic_error(message));
        } catch (...) {
            return std::current_exception();
        }
    }
    return {};
}

template <typename run_type>
void build_worker_listener_controls(listener_control_list& controls, std::size_t worker_count, runtime_control_completion& publication, const run_type& run) {
    controls.reserve(worker_count);
    for (std::size_t index = 0; index < worker_count; ++index) {
        controls.emplace_back(publication.make_command([run, index](const auto& receipt) mutable {
            std::exception_ptr failure;
            try {
                run(index);
            } catch (...) {
                failure = std::current_exception();
            }
            receipt.complete(std::move(failure));
        }));
    }
}

template <typename post_type>
[[nodiscard]] bool dispatch_worker_listener_controls(listener_control_list& controls, const post_type& post, std::exception_ptr& posting_failure) noexcept {
    bool posted = true;
    try {
        for (std::size_t index = 0; index < controls.size() && posted; ++index) {
            posted = post(index, std::move(controls[index]));
        }
    } catch (...) {
        posting_failure = std::current_exception();
        posted = false;
    }
    controls.clear();
    return posted;
}

struct always_dispatch_control final {
    [[nodiscard]] constexpr bool operator()() const noexcept {
        return true;
    }
};

struct caller_shutdown_stop final {
    worker_shutdown_registration shutdown_registration_;
    stop_source source_;

    void worker_stopping() noexcept {
        (void)source_.request_stop();
    }
};

// Builds per-worker controls, optionally runs `before_dispatch` once every
// control is allocated (returning false skips posting), dispatches every
// control, awaits full execution and destruction, and rethrows any failure.
// `run` accepts `(std::size_t worker_index)` or, when workers retain an async
// lifetime receipt, `(std::size_t worker_index, std::shared_ptr<void> receipt)`.
template <typename run_type, typename post_type, typename before_dispatch_type = always_dispatch_control>
[[nodiscard]] task<void> run_worker_control_round(worker_ref caller, std::size_t worker_count, run_type run, post_type post, const char* stopped_message, before_dispatch_type before_dispatch = {}) {
    runtime_control_completion completion(std::move(caller));
    listener_control_list controls;
    if constexpr (std::invocable<const run_type&, std::size_t, std::shared_ptr<void>>) {
        auto lifetime = std::make_shared<runtime_control_completion::receipt>(completion.make_receipt());
        build_worker_listener_controls(controls, worker_count, completion, [run = std::move(run), receipt = std::move(lifetime)](std::size_t worker_index) {
            run(worker_index, receipt);
        });
    } else {
        build_worker_listener_controls(controls, worker_count, completion, std::move(run));
    }
    std::exception_ptr posting_failure;
    bool posted = false;
    if constexpr (std::is_void_v<std::invoke_result_t<before_dispatch_type&>>) {
        before_dispatch();
        posted = dispatch_worker_listener_controls(controls, post, posting_failure);
    } else {
        posted = before_dispatch() && dispatch_worker_listener_controls(controls, post, posting_failure);
    }
    controls.clear();
    co_await completion.wait();
    if (auto failure = listener_control_round_failure(completion, posted, worker_count, stopped_message, posting_failure)) {
        std::rethrow_exception(failure);
    }
}

#if defined(_WIN32)
template <typename pin_type>
void prepare_acceptor_listeners(const pin_type& pin, std::span<const listener_entry> entries) {
    auto& acceptor = pin.acceptor();
    for (const auto& entry : entries) {
        if (!entry.external_) {
#if defined(RUVIA_ENABLE_HTTP3)
            acceptor.prepare_listener(entry.slot_, entry.http3_slot_, entry.definition_, pin.http3_directory());
#else
            acceptor.prepare_listener(entry.slot_, entry.http3_slot_, entry.definition_);
#endif
        }
    }
}

template <typename run_type>
[[nodiscard]] move_only_function<void()> build_acceptor_listener_control(windows_acceptor& acceptor, runtime_control_completion& publication, run_type run) {
    return publication.make_command([&acceptor, run = std::move(run)](const auto& receipt) mutable {
        std::exception_ptr failure;
        try {
            run(acceptor);
        } catch (...) {
            failure = std::current_exception();
        }
        receipt.complete(std::move(failure));
    });
}
#endif

template <typename derived_type>
class server_listener_backend {
public:
    [[nodiscard]] static std::shared_ptr<listener_backend> make_listener_backend(std::shared_ptr<derived_type> target) {
        static constexpr listener_backend::operations ops{
            .own_ = [](void* self, listen_config_source source) {
            return static_cast<derived_type*>(self)->own_listener_configs(source);
        },
            .add_ = [](void* self, worker_ref caller, owned_listen_configs input, std::shared_ptr<prepared_listener_state> transaction) {
            return static_cast<derived_type*>(self)->add(std::move(caller), std::move(input), std::move(transaction));
        },
            .remove_ = [](void* self, worker_ref caller, asio::ip::tcp::endpoint target_endpoint, listener_remove_options options) {
            return static_cast<derived_type*>(self)->remove(std::move(caller), std::move(target_endpoint), options);
        },
            .wait_connections_ = [](void* self, worker_ref caller, asio::ip::tcp::endpoint target_endpoint, operation_options options) {
            return static_cast<derived_type*>(self)->wait_connections(std::move(caller), std::move(target_endpoint), std::move(options));
        },
            .replace_tls_ = [](void* self, worker_ref caller, asio::ip::tcp::endpoint target_endpoint, owned_tls_config config) {
            return static_cast<derived_type*>(self)->replace_tls(std::move(caller), std::move(target_endpoint), std::move(config));
        },
            .close_connection_ = [](void* self, worker_ref caller, std::uint64_t connection_id) {
            return static_cast<derived_type*>(self)->close_connection(std::move(caller), connection_id);
        },
#if !defined(_WIN32)
            .duplicate_ = [](void* self, worker_ref caller, asio::ip::tcp::endpoint target_endpoint) {
            return static_cast<derived_type*>(self)->duplicate(std::move(caller), std::move(target_endpoint));
        },
#endif
            .stats_ = [](const void* self) {
            return static_cast<const derived_type*>(self)->stats();
        },
        };
        return std::make_shared<listener_backend>(std::move(target), ops);
    }

    [[nodiscard]] task<void> add(worker_ref caller, owned_listen_configs input, std::shared_ptr<prepared_listener_state> transaction) {
        return run_add(derived().shared_from_this(), std::move(caller), std::move(input), std::move(transaction));
    }

    [[nodiscard]] task<void> remove(worker_ref caller, asio::ip::tcp::endpoint target, listener_remove_options options) {
        return run_remove(derived().shared_from_this(), std::move(caller), target, options);
    }

    [[nodiscard]] task<void> wait_connections(worker_ref caller, asio::ip::tcp::endpoint target, operation_options options) {
        return run_wait_connections(derived().shared_from_this(), std::move(caller), target, std::move(options));
    }

    [[nodiscard]] task<void> replace_tls(worker_ref caller, asio::ip::tcp::endpoint target, owned_tls_config config) {
        return run_replace_tls(derived().shared_from_this(), std::move(caller), target, std::move(config));
    }

    [[nodiscard]] task<bool> close_connection(worker_ref caller, std::uint64_t connection_id) {
        return run_close_connection(derived().shared_from_this(), std::move(caller), connection_id);
    }

#if !defined(_WIN32)
    [[nodiscard]] task<listener_sockets> duplicate(worker_ref caller, asio::ip::tcp::endpoint target) {
        return run_duplicate(derived().shared_from_this(), std::move(caller), target);
    }
#endif

protected:
    template <typename pin_type>
    [[nodiscard]] static http_server_stats aggregate_stats(const pin_type& pin) {
        http_server_stats total;
        for (std::size_t index = 0; index < pin.worker_count(); ++index) {
            const auto sample = pin.worker_stats(index);
            total.active_connections_ += sample.active_connections_;
            total.connections_refused_ += sample.connections_refused_;
            total.connection_failures_ += sample.connection_failures_;
            total.accept_failures_ += sample.accept_failures_;
            total.worker_failures_ += sample.worker_failures_;
            append_listener_stats(total, sample);
        }
#if defined(_WIN32)
        total.connections_refused_ += pin.acceptor().refused();
        total.accept_failures_ += pin.acceptor().accept_failures();
#endif
        return total;
    }

    static task<void> run_add(std::shared_ptr<derived_type> self, worker_ref caller, owned_listen_configs input, std::shared_ptr<prepared_listener_state> transaction) {
        const auto serialized = co_await self->control_gate().acquire(caller);
        // Keep the gate's owner in this frame until the lease is released.
        co_await run_add_locked(*self, std::move(caller), std::move(input), false, std::move(transaction));
    }

    static task<void> run_add_locked(derived_type& self, worker_ref caller, owned_listen_configs input, bool external, std::shared_ptr<prepared_listener_state> transaction) {
        auto pin = self.pin_running_runtime("listeners can be added only while the host is running");
        auto& catalog = self.catalog();
        catalog.check_conflict(input);
        auto candidate = co_await self.prepare_addition_candidate(pin, caller, std::move(input), external);
        if (!caller.accepting() || !self.backend_running()) {
            throw std::logic_error("listener control is stopping");
        }
        auto& entries = candidate.entries_;
        catalog.allocate(entries);
        const auto worker_count = pin.worker_count();
        const auto count = entries.size();
        const auto first_slot = entries.front().slot_;

        runtime_control_completion prepared_completion(caller);
        runtime_control_completion discarded_completion(caller);
        runtime_control_completion opened_completion(caller);
        listener_control_list prepare_controls;
        listener_control_list discard_controls;
        listener_control_list open_controls;
        build_worker_listener_controls(prepare_controls, worker_count, prepared_completion, [&pin, &candidate](std::size_t worker_index) {
            auto& connections = pin.connections(worker_index);
            auto sessions = candidate.sessions_.empty() ? http_server_listener_sessions{} : std::move(candidate.sessions_[worker_index]);
            connections.prepare_listeners(candidate.entries_, std::move(sessions)
#if defined(RUVIA_ENABLE_HTTP3)
                                                                  ,
                pin.http3_directory()
#endif
            );
        });
        build_worker_listener_controls(discard_controls, worker_count, discarded_completion, [&pin, first_slot, count, receipt = std::make_shared<runtime_control_completion::receipt>(discarded_completion.make_receipt())](std::size_t worker_index) {
            auto& connections = pin.connections(worker_index);
            for (std::size_t index = 0; index < count; ++index) {
                connections.discard_listener(first_slot + index, receipt);
            }
        });
        build_worker_listener_controls(open_controls, worker_count, opened_completion, [&pin, first_slot, count](std::size_t worker_index) {
            auto& connections = pin.connections(worker_index);
            for (std::size_t index = 0; index < count; ++index) {
                connections.open_listener(first_slot + index);
            }
        });

#if defined(_WIN32)
        auto* const acceptor = external ? nullptr : &pin.acceptor();
        move_only_function<void()> prepare_acceptor;
        move_only_function<void()> discard_acceptor;
        runtime_control_completion accepting_completion(caller);
        move_only_function<void()> open_acceptor;
        if (acceptor != nullptr) {
            prepare_acceptor = build_acceptor_listener_control(*acceptor, prepared_completion, [&entries, &pin](windows_acceptor&) {
                prepare_acceptor_listeners(pin, entries);
            });
            discard_acceptor = build_acceptor_listener_control(*acceptor, discarded_completion, [first_slot, count, receipt = std::make_shared<runtime_control_completion::receipt>(discarded_completion.make_receipt())](windows_acceptor& target) noexcept {
                for (std::size_t index = 0; index < count; ++index) {
                    target.discard_listener(first_slot + index, receipt);
                }
            });
            open_acceptor = build_acceptor_listener_control(*acceptor, accepting_completion, [first_slot, count](windows_acceptor& target) noexcept {
                for (std::size_t index = 0; index < count; ++index) {
                    target.open_listener(first_slot + index);
                }
            });
        }
        const std::size_t prepare_targets = worker_count + (acceptor != nullptr ? 1U : 0U);
#else
        const std::size_t prepare_targets = worker_count;
#endif

#if defined(RUVIA_ENABLE_HTTP3) && !defined(_WIN32)
        // Allocate the rollback commands before acquiring UDP sockets.
        auto* const directory = pin.http3_directory();
        if (directory != nullptr) {
            try {
                for (const auto& entry : entries) {
                    if (entry.http3_slot_) {
                        const auto& definition = entry.definition_;
                        const auto& http3 = *definition.http3_;
                        directory->prepare_listener_sockets(*entry.http3_slot_, {definition.endpoint_.address(), http3.port_}, *http3.secret_, definition.inherited_sockets_.get(), definition.ipv6_only_);
                    }
                }
            } catch (...) {
                close_unclaimed(*directory, entries);
                throw;
            }
        }
#endif
        std::exception_ptr posting_failure;
        bool posted = post_worker_controls(pin, prepare_controls, posting_failure);
#if defined(_WIN32)
        if (acceptor != nullptr) {
            if (posted) {
                posted = acceptor->post_control(std::move(prepare_acceptor));
            }
            prepare_acceptor = nullptr;
        }
#endif
        co_await prepared_completion.wait();
        auto failure = listener_control_round_failure(prepared_completion, posted, prepare_targets, "the host began stopping before every worker prepared the listeners", posting_failure);
        if (!failure && transaction) {
            try {
                co_await prepared_listener_access::checkpoint(*transaction, pin.worker_stop_token(0));
            } catch (...) {
                failure = std::current_exception();
            }
        }
        if (!failure) {
            posting_failure = nullptr;
            posted = self.backend_running() && post_worker_controls(pin, open_controls, posting_failure);
            open_controls.clear();
            co_await opened_completion.wait();
            failure = listener_control_round_failure(opened_completion, posted, worker_count, "the host began stopping before every worker accepted the listeners", posting_failure);
#if defined(_WIN32)
            if (!failure && acceptor != nullptr) {
                posted = self.backend_running() && acceptor->post_control(std::move(open_acceptor));
                open_acceptor = nullptr;
                co_await accepting_completion.wait();
                failure = listener_control_round_failure(accepting_completion, posted, 1, "the host began stopping before the acceptor accepted the listeners");
            }
#endif
        }
        // The control gate preserves the storage reserved before the checkpoint.
        // Publication only transfers prepared entries; shutdown can still win.
        if (!failure) {
            try {
                if (!self.backend_running()) {
                    throw std::logic_error("the host began stopping before every worker accepted the listeners");
                }
                for (auto& entry : entries) {
                    entry.release_run_resources();
                }
                catalog.commit(entries);
            } catch (...) {
                failure = std::current_exception();
            }
        }
        if (failure) {
            std::exception_ptr ignored_posting;
            (void)post_worker_controls(pin, discard_controls, ignored_posting);
#if defined(_WIN32)
            if (acceptor != nullptr) {
                (void)acceptor->post_control(std::move(discard_acceptor));
                discard_acceptor = nullptr;
            }
#endif
            co_await discarded_completion.wait();
            if (auto rollback_failure = discarded_completion.failure()) {
                report_unhandled_failure("listener rollback", rollback_failure);
            }
#if defined(RUVIA_ENABLE_HTTP3) && !defined(_WIN32)
            if (directory != nullptr) {
                close_unclaimed(*directory, entries);
            }
#endif
            std::rethrow_exception(failure);
        }
    }

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }

#if defined(RUVIA_ENABLE_HTTP3) && !defined(_WIN32)
    static void close_unclaimed(http3_worker_directory& directory, std::span<const listener_entry> entries) noexcept {
        for (const auto& entry : entries) {
            if (entry.http3_slot_) {
                directory.close_unclaimed_listener_sockets(*entry.http3_slot_);
            }
        }
    }
#endif

    template <typename pin_type>
    [[nodiscard]] static bool post_worker_controls(pin_type& pin, listener_control_list& controls, std::exception_ptr& posting_failure) noexcept {
        return dispatch_worker_listener_controls(controls, [&pin](std::size_t worker_index, move_only_function<void()> command) {
            return pin.post_worker_control(worker_index, std::move(command));
        }, posting_failure);
    }

    template <typename pin_type, typename run_type, typename before_dispatch_type = always_dispatch_control>
    [[nodiscard]] static task<void> run_worker_round(pin_type& pin, worker_ref caller, run_type run, const char* stopped_message, before_dispatch_type before_dispatch = {}) {
        return run_worker_control_round(
            std::move(caller), pin.worker_count(), std::move(run),
            [&pin](std::size_t worker_index, move_only_function<void()> command) {
            return pin.post_worker_control(worker_index, std::move(command));
        },
            stopped_message, std::move(before_dispatch));
    }

    static task<void> run_remove(std::shared_ptr<derived_type> self, worker_ref caller, asio::ip::tcp::endpoint target, listener_remove_options options) {
        const auto serialized = co_await self->control_gate().acquire(caller);
        auto pin = self->pin_running_runtime("listeners can be removed only while the host is running");
        auto& catalog = self->catalog();
        const auto entry = catalog.find(target);
        const auto slot = entry->slot_;

#if defined(_WIN32)
        if (!entry->external_) {
            auto& acceptor = pin.acceptor();
            runtime_control_completion accepting_completion(caller);
            auto accepting_lifetime = std::make_shared<runtime_control_completion::receipt>(accepting_completion.make_receipt());
            const bool accepting_posted = acceptor.post_control(build_acceptor_listener_control(acceptor, accepting_completion, [slot, receipt = std::move(accepting_lifetime)](windows_acceptor& target_acceptor) {
                target_acceptor.remove_listener(slot, receipt);
            }));
            co_await accepting_completion.wait();
            if (auto failure = listener_control_round_failure(accepting_completion, accepting_posted, 1, "the host began stopping before the acceptor removed the listener")) {
                std::rethrow_exception(failure);
            }
        }
#endif

        co_await run_worker_round(
            pin, std::move(caller),
            [&pin, slot, options](std::size_t worker_index, std::shared_ptr<void> receipt) {
            pin.connections(worker_index).remove_listener(slot, std::move(receipt), options);
        },
            "the host began stopping before every worker removed the listener",
            [backend = self.get()] {
            return backend->backend_running();
        });
        if (!self->backend_running()) {
            throw std::logic_error("the host began stopping before every worker removed the listener");
        }
        catalog.remove(entry);
    }

    static task<void> run_wait_connections(std::shared_ptr<derived_type> self, worker_ref caller, asio::ip::tcp::endpoint target, operation_options options) {
        const operation_deadline deadline(options.timeout_);
        using runtime_pin = decltype(self->pin_running_runtime(""));
        std::optional<runtime_pin> pin;
        std::vector<std::shared_ptr<connection_count>> counts;
        std::vector<stop_token> stops;
        {
            const auto serialized = co_await self->control_gate().acquire(caller);
            pin.emplace(self->pin_running_runtime("connections can be awaited only while the host is running"));
            // Removed listeners still own their last generation's connections.
            counts.reserve(pin->worker_count());
            stops.reserve(pin->worker_count() + 2);
            for (std::size_t index = 0; index != pin->worker_count(); ++index) {
                counts.push_back(pin->connections(index).listener_connections(target));
                stops.push_back(pin->worker_stop_token(index));
            }
        }
        auto caller_stop = std::make_shared<caller_shutdown_stop>();
        if (caller.register_shutdown(caller_stop, &caller_shutdown_stop::shutdown_registration_)) {
            stops.push_back(caller_stop->source_.token());
        }
        stops.push_back(std::move(options.stop_token_));
        const stop_group stopping(stops);
        std::vector<stop_token>{}.swap(stops);
        const operation_options wait_options{.timeout_ = deadline.timeout(), .stop_token_ = stopping.token()};
        for (;;) {
            if (deadline.expired()) {
                operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "wait_connections_closed");
            }
            if (wait_options.stop_token_.stop_requested()) {
                operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "wait_connections_closed");
            }
            auto* busy = connection_count::first_active(counts);
            if (busy == nullptr) {
                co_return;
            }
            const auto result = co_await busy->wait_idle(caller, wait_options);
            if (!result.has_value()) {
                operation_abort_guard::throw_cause(result.status() == wait_status::timed_out ? operation_abort_cause::timed_out : operation_abort_cause::cancelled, "wait_connections_closed");
            }
        }
    }

    static task<void> run_replace_tls(std::shared_ptr<derived_type> self, worker_ref caller, asio::ip::tcp::endpoint target, owned_tls_config input) {
        const auto serialized = co_await self->control_gate().acquire(caller);
        auto pin = self->pin_running_runtime("TLS identities can be replaced only while the host is running");
        auto& catalog = self->catalog();
        const auto entry = catalog.validate_replace_tls(target, input.config_);
        auto identities = co_await run_listener_control_blocking(caller, [input = std::move(input)]() mutable {
            return load_http_server_tls_identities(input.config_);
        });
        if (!self->backend_running()) {
            throw std::logic_error("the host began stopping before TLS identities could be replaced");
        }
        co_await run_worker_round(
            pin, std::move(caller),
            [&pin, slot = entry->slot_, identities](std::size_t worker_index) {
            pin.connections(worker_index).adopt_tls_identities(slot, identities);
        },
            "the host began stopping before every worker adopted the TLS identities");
        if (!self->backend_running()) {
            throw std::logic_error("the host began stopping before every worker adopted the TLS identities");
        }
        catalog.replace_tls(entry, std::move(identities));
    }

    static task<bool> run_close_connection(std::shared_ptr<derived_type> self, worker_ref caller, std::uint64_t connection_id) {
        const auto serialized = co_await self->control_gate().acquire(caller);
        auto pin = self->pin_running_runtime("connections can be closed only while the host is running");
        std::atomic<bool> closed{false};

        co_await run_worker_round(
            pin, std::move(caller),
            [&pin, connection_id, &closed](std::size_t worker_index) {
            if (pin.connections(worker_index).close_connection(connection_id)) {
                closed.store(true, std::memory_order_release);
            }
        },
            "the host began stopping before every worker accepted the connection control");
        co_return closed.load(std::memory_order_acquire);
    }

#if !defined(_WIN32)
    static task<listener_sockets> run_duplicate(std::shared_ptr<derived_type> self, worker_ref caller, asio::ip::tcp::endpoint target) {
        const auto serialized = co_await self->control_gate().acquire(caller);
        auto pin = self->pin_running_runtime("listener sockets can be duplicated only while the host is running");
        const auto& entry = *self->catalog().find(target);
        std::vector<listener_socket_duplicates> duplicates(pin.worker_count());

        listener_sockets result;
        auto& tcp = std::holds_alternative<http_server_listener_definition::tls>(entry.definition_.transport_) ? result.https_ : result.http_;
        try {
            co_await run_worker_round(
                pin, std::move(caller),
                [&pin, slot = entry.slot_, &duplicates](std::size_t worker_index) {
                duplicates[worker_index] = pin.connections(worker_index).duplicate_listener(slot);
            },
                "the host began stopping before every worker duplicated its sockets");
            tcp.reserve(duplicates.size());
            if (entry.http3_slot_) {
                result.http3_.reserve(duplicates.size());
            }
        } catch (...) {
            for (const auto& duplicate : duplicates) {
                close_native_socket(duplicate.tcp_);
                close_native_socket(duplicate.udp_);
            }
            throw;
        }
        for (const auto& duplicate : duplicates) {
            tcp.push_back(duplicate.tcp_);
            if (entry.http3_slot_) {
                result.http3_.push_back(duplicate.udp_);
            }
        }
        co_return result;
    }
#endif
};

}  // namespace ruvia::detail
