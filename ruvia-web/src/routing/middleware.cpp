#include "ruvia/middleware.h"

#include <array>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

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

[[nodiscard]] std::size_t applicable_frame(const detail::middleware_chain& chain, std::size_t index, const context& context_value) noexcept {
    if (chain.scopes_.empty()) {
        return index;
    }
    // The same path the route table resolved this request against.
    const auto path = detail::context_access::request(context_value).path();
    while (index < chain.frames_.size() && !detail::path_is_under_prefix(path, chain.scopes_[index])) {
        ++index;
    }
    return index;
}

}  // namespace

namespace detail {

struct next_access final {
    [[nodiscard]] static next* construct_at(void* storage, next_state state_value) noexcept {
        return ::new (storage) next(state_value);
    }
};

struct pipeline_coordinator_state final {
    enum class step_event : std::uint8_t {
        none,
        next_requested,
        task_completed,
    };

    // The slot owns the lifetime; the inactive member provides natural alignment.
    template <typename value_type>
    union hop_storage {
        hop_storage() noexcept {}
        ~hop_storage() {}

        value_type value_;
    };

    struct hop_slot final {
        hop_slot() noexcept = default;
        hop_slot(const hop_slot&) = delete;
        hop_slot& operator=(const hop_slot&) = delete;
        ~hop_slot() {
            reset_next();
            reset_awaiter();
        }

        void emplace_awaiter(task<void>&& task_value) {
            awaiter_ = ::new (static_cast<void*>(std::addressof(awaiter_storage_.value_))) task_awaiter<void>(std::move(task_value).operator co_await());
        }

        void reset_awaiter() noexcept {
            if (awaiter_ != nullptr) {
                std::exchange(awaiter_, nullptr)->~task_awaiter<void>();
            }
        }

        void emplace_next(next_state state_value) noexcept {
            reset_next();
            next_ = next_access::construct_at(std::addressof(next_storage_.value_), state_value);
        }

        void reset_next() noexcept {
            if (next_ != nullptr) {
                std::exchange(next_, nullptr)->~next();
            }
        }

        hop_storage<task_awaiter<void>> awaiter_storage_{};
        task_awaiter<void>* awaiter_{nullptr};
        next_state::control_type control_{};
        hop_storage<next> next_storage_{};
        next* next_{nullptr};
        std::coroutine_handle<> paused_continuation_{};
        std::exception_ptr next_exception_{};
    };

    static constexpr std::size_t inline_capacity = 8;

    pipeline_coordinator_state(const middleware_chain& chain, context& context_value, std::size_t max_hops) :
        chain_(chain),
        context_(context_value) {
        if (max_hops > inline_capacity) {
            heap_hops_ = std::make_unique<hop_slot[]>(max_hops);
        }
    }

    pipeline_coordinator_state(const pipeline_coordinator_state&) = delete;
    pipeline_coordinator_state& operator=(const pipeline_coordinator_state&) = delete;

    [[nodiscard]] hop_slot& slot_at(std::size_t index) noexcept {
        return heap_hops_ != nullptr ? heap_hops_[index] : inline_hops_[index];
    }

    const middleware_chain& chain_;
    context& context_;
    std::coroutine_handle<> coordinator_handle_{};
    step_event event_{step_event::none};
    std::coroutine_handle<> incoming_continuation_{};
    std::size_t depth_{0};
    std::array<hop_slot, inline_capacity> inline_hops_{};
    std::unique_ptr<hop_slot[]> heap_hops_{};
};

namespace {

struct pipeline_step_awaiter final {
    pipeline_coordinator_state& coordinator_;
    pipeline_coordinator_state::hop_slot& slot_;
    bool starting_;

    [[nodiscard]] bool await_ready() const noexcept {
        return starting_ && slot_.awaiter_->await_ready();
    }

    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> self_handle) noexcept {
        coordinator_.coordinator_handle_ = self_handle;
        coordinator_.event_ = pipeline_coordinator_state::step_event::none;
        coordinator_.incoming_continuation_ = {};
        if (starting_) {
            return slot_.awaiter_->await_suspend(self_handle);
        }
        return slot_.paused_continuation_;
    }

    void await_resume() noexcept {}
};

}  // namespace

bool prepare_next_await(next_state& state_value) {
    if (state_value.invocation_ == next_state::invocation_type::expired || state_value.coordinator_ == nullptr || state_value.context_ == nullptr) {
        return true;
    }
    auto& context_value = *state_value.context_;
    context_access::services(context_value).require_handler_time();
    if (state_value.invocation_ != next_state::invocation_type::ready) {
        store_next_misuse_error(context_value, "next() called multiple times", "next_called_multiple_times");
        return true;
    }
    if (detail::context_access::has_response(context_value)) {
        store_next_misuse_error(context_value, "next() called after response was already set", "next_called_after_response");
        return true;
    }
    return false;
}

std::coroutine_handle<> suspend_next_await(const next_state& state_value, std::coroutine_handle<> continuation) noexcept {
    auto& coord = *state_value.coordinator_;
    coord.event_ = pipeline_coordinator_state::step_event::next_requested;
    coord.incoming_continuation_ = continuation;
    return coord.coordinator_handle_;
}

void resume_next_await(const next_state& state_value) {
    if (state_value.coordinator_ == nullptr) {
        return;
    }
    auto& slot = state_value.coordinator_->slot_at(state_value.slot_index_);
    if (slot.next_exception_ != nullptr) {
        std::rethrow_exception(std::exchange(slot.next_exception_, nullptr));
    }
}

task<void> run_chain(const middleware_chain& chain, context& context_value) {
    enum class pipeline_phase : std::uint8_t {
        before,
        terminal,
        after,
    };

    const std::size_t frame_count = chain.frames_.size();
    pipeline_coordinator_state coord(chain, context_value, frame_count);
    std::size_t index = 0;
    pipeline_phase phase = pipeline_phase::before;

    for (;;) {
        std::exception_ptr failure;
        if (phase == pipeline_phase::before) {
            index = applicable_frame(chain, index, context_value);
            if (index >= frame_count) {
                phase = pipeline_phase::terminal;
                continue;
            }
            auto& slot = coord.slot_at(coord.depth_);
            slot.control_ = next_state::control_type{};
            slot.paused_continuation_ = {};
            slot.next_exception_ = {};
            slot.emplace_next(next_state{
                .coordinator_ = &coord,
                .context_ = &context_value,
                .control_ = &slot.control_,
                .slot_index_ = coord.depth_,
                .invocation_ = next_state::invocation_type::ready,
            });
            try {
                auto mw_task = chain.frames_[index](context_value, *slot.next_);
                slot.emplace_awaiter(std::move(mw_task));
            } catch (...) {
                slot.control_.expire();
                slot.reset_next();
                slot.reset_awaiter();
                failure = std::current_exception();
            }
            if (failure == nullptr) {
                co_await pipeline_step_awaiter{coord, slot, /*starting_=*/true};
                if (coord.event_ == pipeline_coordinator_state::step_event::next_requested) {
                    slot.paused_continuation_ = coord.incoming_continuation_;
                    ++coord.depth_;
                    ++index;
                    continue;
                }
                slot.control_.expire();
                slot.reset_next();
                try {
                    slot.awaiter_->await_resume();
                } catch (...) {
                    failure = std::current_exception();
                }
                slot.reset_awaiter();
                if (failure == nullptr) {
                    if (coord.depth_ == 0) {
                        co_return;
                    }
                    phase = pipeline_phase::after;
                    continue;
                }
            }
        } else if (phase == pipeline_phase::terminal) {
            try {
                if (const auto* buffered = std::get_if<route_handler>(&chain.terminal_)) {
                    detail::context_access::set_response(context_value, co_await (*buffered)(context_access::buffered(context_value)));
                } else if (const auto* stream = std::get_if<route_stream_handler>(&chain.terminal_)) {
                    co_await (*stream)(context_access::stream(context_value));
                }
            } catch (...) {
                failure = std::current_exception();
            }
            if (failure == nullptr) {
                if (coord.depth_ == 0) {
                    co_return;
                }
                phase = pipeline_phase::after;
                continue;
            }
        } else {
            // pipeline_phase::after: resume each paused middleware frame in LIFO order.
            --coord.depth_;
            auto& slot = coord.slot_at(coord.depth_);
            co_await pipeline_step_awaiter{coord, slot, /*starting_=*/false};
            slot.control_.expire();
            slot.reset_next();
            try {
                slot.awaiter_->await_resume();
            } catch (...) {
                failure = std::current_exception();
            }
            slot.reset_awaiter();
            if (failure == nullptr) {
                if (coord.depth_ == 0) {
                    co_return;
                }
                continue;
            }
        }

        // Handle captured failure outside catch blocks (C++20 forbids co_await in catch).
        if (coord.depth_ == 0) {
            std::rethrow_exception(failure);
        }
        std::exception_ptr finalize_failure;
        try {
            co_await chain.table_.finalize_failure<void>(context_value, std::move(failure));
        } catch (...) {
            finalize_failure = std::current_exception();
        }
        if (finalize_failure != nullptr) {
            coord.slot_at(coord.depth_ - 1).next_exception_ = std::move(finalize_failure);
        }
        phase = pipeline_phase::after;
    }
}

}  // namespace detail

next::awaitable next::operator()() & {
    auto state_value = state_;
    auto* control = state_value.control_;
    state_value.invocation_ = control == nullptr ? detail::next_state::invocation_type::expired : control->begin_invocation();
    return awaitable(state_value);
}

next::awaitable::awaiter next::awaitable::operator co_await() && {
    auto state_value = state_;
    if (phase_ == phase_type::awaited) {
        state_value.invocation_ = detail::next_state::invocation_type::repeated;
    }
    phase_ = phase_type::awaited;
    const bool ready = detail::prepare_next_await(state_value);
    return awaiter(state_value, ready);
}

detail::middleware_chain detail::route_table::route_chain(const route_entry& route) const noexcept {
    const auto offset = route.middleware_offset();
    const auto count = route.middleware_count();
    return middleware_chain{.table_ = *this, .frames_ = std::span<const route_middleware>(middleware_frames_).subspan(offset, count), .scopes_ = route.has_conditional_middleware() ? std::span<const std::string_view>(plan_->middleware_scopes_).subspan(offset, count) : std::span<const std::string_view>{}, .terminal_ = {}};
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
    auto operation = !route.has_middleware() ? resolved.handler()(context_value) : respond_through_chain(route_chain(route), context_value, resolved.handler());
    if (route.method() == http_known_method::head) {
        return mark_explicit_head_route_response(std::move(operation));
    }
    return operation;
}

task<http_response> detail::route_table::respond_through_chain(middleware_chain chain, buffered_context& context_value, route_handler terminal) const {
    auto& base_context = detail::context_access::middleware(context_value);
    if (chain.frames_.empty()) {
        // An unmatched handler can set overrides even without middleware.
        // Skip the coordinator, but keep the same final policy application.
        context_access::set_response(base_context, co_await terminal(context_value));
    } else {
        chain.terminal_ = terminal;
        co_await run_chain(chain, base_context);
    }
    if (detail::context_access::has_response(base_context)) {
        co_return detail::context_access::take_response(base_context);
    }
    if (auto exception = base_context.exception()) {
        co_return co_await finalize_failure(base_context, exception);
    }
    throw std::logic_error("context is not finalized; middleware must set a response or await next()");
}

task<http_response> detail::route_table::run_unmatched_chain(buffered_context& context_value, route_handler terminal) const {
    const auto offset = plan_->unmatched_middleware_offset_;
    const auto count = plan_->unmatched_middleware_count_;
    return respond_through_chain(middleware_chain{.table_ = *this, .frames_ = std::span<const route_middleware>(middleware_frames_).subspan(offset, count), .scopes_ = plan_->unmatched_conditional_middleware_ ? std::span<const std::string_view>(plan_->middleware_scopes_).subspan(offset, count) : std::span<const std::string_view>{}, .terminal_ = {}}, context_value, terminal);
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
