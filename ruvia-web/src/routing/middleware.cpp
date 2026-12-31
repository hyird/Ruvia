#include "ruvia/middleware.h"

#include <array>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "context/context_access.h"
#include "routing/route_path_segment.h"
#include "routing/route_table.h"
#include "ruvia/context.h"
#include "ruvia/http_error.h"
#include "ruvia/http_response.h"
#include "ruvia/task.h"

namespace ruvia {
namespace {

void store_next_misuse_error(context& context_value, const char* message, std::string_view code) {
    detail::context_access::set_error(context_value, std::make_exception_ptr(std::logic_error(message)));
    detail::context_access::set_response(context_value, detail::make_default_error_response(http_error_view{.status_ = ruvia::http_status::internal_server_error, .code_ = code, .message_ = message}));
}

}  // namespace

namespace detail {

// A single cold task has two ways to return control to the coordinator:
// next() parks its caller here, or final_suspend completes the task. Only
// completion consumes the result; a parked caller resumes exactly once.
struct middleware_invocation final {
    middleware_invocation(context& request, task<void> operation) :
        request_(request),
        task_(std::move(operation).operator co_await()) {}

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }

    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> coordinator) {
        if (paused_) {
            return std::exchange(paused_, {});
        }
        coordinator_ = coordinator;
        return task_.await_suspend(coordinator);
    }

    void await_resume() {
        if (!paused_) {
            task_.await_resume();
        }
    }

    context& request_;
    std::coroutine_handle<> coordinator_{};
    std::coroutine_handle<> paused_{};
    std::exception_ptr failure_;
    task_awaiter<void> task_;
};

// Slots are never reused. The borrowed next handle stays valid through the
// outermost post-handler even after its own task has been retired.
struct middleware_slot final {
    next next_{*this};
    std::optional<middleware_invocation> active_;
};

}  // namespace detail

next::awaitable next::operator()() & {
    return awaitable(slot_, !std::exchange(invoked_, true));
}

next::awaitable::awaiter next::awaitable::operator co_await() && {
    auto& active = slot_.active_;
    if (!active) {
        return awaiter(nullptr);
    }
    auto& request = active->request_;
    detail::context_access::services(request).require_handler_time();
    if (!std::exchange(first_, false)) {
        store_next_misuse_error(request, "next() called multiple times", "next_called_multiple_times");
    } else if (detail::context_access::has_response(request)) {
        store_next_misuse_error(request, "next() called after respond()", "next_called_after_response");
    } else {
        return awaiter(&*active);
    }
    return awaiter(nullptr);
}

std::coroutine_handle<> next::awaitable::awaiter::await_suspend(std::coroutine_handle<> continuation) noexcept {
    invocation_->paused_ = continuation;
    return invocation_->coordinator_;
}

void next::awaitable::awaiter::await_resume() {
    if (invocation_ && invocation_->failure_) {
        std::rethrow_exception(std::exchange(invocation_->failure_, {}));
    }
}

task<void> detail::route_table::run_chain(const middleware_chain& chain, context& context_value, middleware_terminal terminal) const {
    std::array<middleware_slot, 8> local;
    std::unique_ptr<middleware_slot[]> overflow;
    if (chain.max_depth_ > local.size()) {
        overflow = std::make_unique<middleware_slot[]>(chain.max_depth_ - local.size());
    }
    const auto slot_at = [&local, &overflow](std::size_t index) noexcept -> middleware_slot& {
        return index < local.size() ? local[index] : overflow[index - local.size()];
    };

    std::size_t depth = 0;
    std::exception_ptr failure;
    try {
        bool downstream = true;
        for (const auto& run : std::span(plan_->middleware_runs_).subspan(chain.offset_, chain.count_)) {
            if (!run.prefix_.empty() && !path_is_under_prefix(context_access::request(context_value).path(), run.prefix_)) {
                continue;
            }
            for (const auto invoke : std::span(middleware_).subspan(run.first_, run.count_)) {
                auto& slot = slot_at(depth++);
                co_await slot.active_.emplace(context_value, invoke(context_value, slot.next_));
                if (!slot.active_->paused_) {
                    downstream = false;
                    break;
                }
            }
            if (!downstream) {
                break;
            }
        }
        if (downstream) {
            if (const auto* buffered = std::get_if<route_handler>(&terminal)) {
                context_access::set_response(context_value, co_await (*buffered)(context_access::buffered(context_value)));
            } else {
                co_await std::get<route_stream_handler>(terminal)(context_access::stream(context_value));
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }

    // Retire each completed task before its parent observes the outcome.
    // A failed start or short circuit has no suspended next() to resume.
    while (depth != 0) {
        auto& active = slot_at(--depth).active_;
        if (active && active->paused_) {
            if (failure) {
                try {
                    co_await finalize_failure<void>(context_value, std::exchange(failure, {}));
                } catch (...) {
                    active->failure_ = std::current_exception();
                }
            }
            try {
                co_await *active;
            } catch (...) {
                failure = std::current_exception();
            }
        }
        active.reset();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

namespace {

task<http_response> mark_explicit_head_route_response(task<http_response> operation) {
    auto response = co_await std::move(operation);
    if (!response.has_fixed_representation() && !response.has_sequence_body() && response.body().empty() && !response.status().is_redirection() && !response.status().is_error()) {
        response.mark_head_metadata_only();
    }
    co_return response;
}

}  // namespace

task<http_response> detail::route_table::invoke_route(const resolved_route& resolved, buffered_context& context_value) const {
    const auto& route = resolved.route();
    if (route.endpoint().buffered() == nullptr) {
        throw std::logic_error("route is not a buffered-response route");
    }
    // Hot path: a route with no middleware goes straight to the handler. The
    // context response slot is only needed when middleware can observe the
    // downstream response through context::response().
    auto operation = !route.has_middleware() ? resolved.handler()(context_value) : respond_through_chain(route.middleware_, context_value, resolved.handler());
    if (route.method() == http_known_method::head) {
        return mark_explicit_head_route_response(std::move(operation));
    }
    return operation;
}

task<http_response> detail::route_table::respond_through_chain(const middleware_chain& chain, buffered_context& context_value, route_handler terminal) const {
    auto& base_context = detail::context_access::middleware(context_value);
    if (chain.empty()) {
        // An unmatched handler can set overrides even without middleware.
        // Skip the coordinator, but keep the same final policy application.
        context_access::set_response(base_context, co_await terminal(context_value));
    } else {
        co_await run_chain(chain, base_context, terminal);
    }
    if (detail::context_access::has_response(base_context)) {
        co_return detail::context_access::take_response(base_context);
    }
    if (auto exception = base_context.exception()) {
        co_return co_await finalize_failure(base_context, exception);
    }
    throw std::logic_error("context is not finalized; middleware must set a response or await next()");
}

template <typename result_type>
task<result_type> detail::route_table::finalize_failure(context& context_value, std::exception_ptr exception) const {
    if (detail::context_access::output_committed(context_value)) {
        detail::context_access::set_error(context_value, std::move(exception));
    } else {
        auto response = co_await respond_exception(context_value, exception);
        detail::context_access::set_response(context_value, std::move(response));
    }
    if constexpr (!std::is_void_v<result_type>) {
        co_return detail::context_access::take_response(context_value);
    }
}

template task<http_response> detail::route_table::finalize_failure<http_response>(context&, std::exception_ptr) const;
template task<void> detail::route_table::finalize_failure<void>(context&, std::exception_ptr) const;

}  // namespace ruvia
