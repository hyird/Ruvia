#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/delivery_result.h"
#include "ruvia/detail/worker_call.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/root_task.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

// Cross-thread job posting to a server's business workers: web_worker_ref is
// the handle application::worker_refs() / worker_for() return, and every
// posted job runs on its worker with a web_worker_context.

namespace ruvia {

namespace detail {
class web_worker_dispatch;
}  // namespace detail

// A job posted with web_worker_ref::post(), submit() or call(): its worker, the
// worker's stop token and, through worker_services_access, the worker's
// resources. Executors and clients bind to this job's own operation lifetime
// and carry no request I/O metrics.
class web_worker_context final : public worker_services_access<web_worker_context> {
public:
    web_worker_context(const web_worker_context&) = delete;
    web_worker_context& operator=(const web_worker_context&) = delete;
    web_worker_context(web_worker_context&&) = delete;
    web_worker_context& operator=(web_worker_context&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

private:
    friend class detail::web_worker_dispatch;
    friend class worker_services_access<web_worker_context>;

    [[nodiscard]] ruvia::worker_services services() const noexcept;

    web_worker_context(const worker_ref& worker_value, const worker_client_registry_view& client_registries, const detail::worker_state_registry* worker_states, const ::ruvia::stop_token& stop_token_value, const ruvia::env* env);
    web_worker_context(worker_ref&&, const worker_client_registry_view&, const detail::worker_state_registry*, const ::ruvia::stop_token&, const ruvia::env*) = delete;
    web_worker_context(const worker_ref&, const worker_client_registry_view&, const detail::worker_state_registry*, ::ruvia::stop_token&&, const ruvia::env*) = delete;
    web_worker_context(worker_ref&&, const worker_client_registry_view&, const detail::worker_state_registry*, ::ruvia::stop_token&&, const ruvia::env*) = delete;

    // The server worker owns these values and joins every posted job before
    // retiring them. Contexts borrow them so starting a job does not copy
    // endpoint or cancellation-state ownership on the worker thread.
    const worker_ref& worker_;
    const ::ruvia::stop_token& stop_token_;
    const detail::worker_state_registry* worker_states_;
    const worker_client_registry_view& client_registries_;
    const ruvia::env* env_;
    // Each posted callback gets an independent operation lifetime. Declared
    // last so cold frames are destroyed before the callback context disappears.
    mutable ::ruvia::capability_scope operation_scope_;
};

using web_worker_post_result = post_result<task<void>(web_worker_context&)>;
using web_worker_submit_result = delivery_result<move_only_function<task<void>(web_worker_context&)>, post_status, post_status::accepted, root_task<void>>;

struct web_worker_stats final {
    std::uint64_t accepted_{0};
    std::uint64_t queue_full_{0};
    std::uint64_t worker_stopping_{0};
    std::uint64_t completed_{0};
    std::uint64_t failed_{0};
    std::size_t outstanding_{0};
};

class web_worker_ref final {
public:
    web_worker_ref() noexcept = default;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool accepting() const noexcept;
    [[nodiscard]] bool is_current() const noexcept;
    [[nodiscard]] worker_id id() const noexcept;
    [[nodiscard]] web_worker_stats stats() const noexcept;

    template <typename fn_type>
        requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>, task<void>>
    [[nodiscard]] web_worker_post_result post(fn_type&& fn) const {
        const auto worker = *this;
        return worker.deliver<web_worker_post_result>(job_type(std::forward<fn_type>(fn)));
    }

    // Same admission as post(), with a root that completes after the callable
    // and its context retire. A queued job discarded on stop completes with
    // operation_canceled; a running job observes the worker's stop token.
    template <typename fn_type>
        requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>, task<void>>
    [[nodiscard]] web_worker_submit_result submit(fn_type&& fn) const {
        const auto worker = *this;
        return worker.deliver<web_worker_submit_result>(job_type(std::forward<fn_type>(fn)));
    }

    // Cold RPC bound to the calling worker. The target owns the callback and
    // its job context even if the caller stops waiting after admission.
    template <typename fn_type>
        requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && detail::remote_task_traits<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>>::is_task
    [[nodiscard]] auto call(fn_type&& fn, operation_options operation = {}) const -> std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&> {
        using result_type = typename std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>::value_type;
        if (detail::is_null_callable(fn)) {
            throw std::invalid_argument("web worker call requires a callable");
        }
        auto worker = *this;
        return detail::dispatch_worker_call<result_type>(std::nullopt, std::move(operation), [target = std::move(worker), fn = std::forward<fn_type>(fn)](auto& prepare_reply) mutable {
            auto prepare = [&fn, &prepare_reply]() -> job_type {
                return [reply = prepare_reply(), fn = std::move(fn)](web_worker_context& context) mutable {
                    return detail::run_remote_target_task<result_type>(std::ref(fn), std::move(reply), context);
                };
            };
            return target.post_factory(prepare);
        });
    }

private:
    friend class detail::web_worker_dispatch;

    web_worker_ref(std::shared_ptr<detail::web_worker_dispatch> dispatch) noexcept;

    using job_type = move_only_function<task<void>(web_worker_context&)>;
    using completion_type = std::shared_ptr<detail::root_result_state<void>>;

    [[nodiscard]] post_status post_factory(function_ref<job_type()> prepare, completion_type* tracked = nullptr) const;
    template <typename result_type>
    [[nodiscard]] result_type deliver(job_type&& job) const;

    // The handle owns a stable terminal endpoint. Server shutdown closes it;
    // retaining a handle cannot retain the server or its io_context.
    std::shared_ptr<detail::web_worker_dispatch> dispatch_;
};

}  // namespace ruvia
