#pragma once

#include <chrono>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "context/context_request_storage.h"
#include "context/context_services.h"
#include "file/static_root_index.h"
#include "ruvia/context.h"
#include "ruvia/http_error.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/task.h"

namespace ruvia::detail {

struct context_access final {
    // An interrupted output operation cannot withdraw what it wrote, so it
    // resets the request: the HTTP/2 or HTTP/3 stream, or the HTTP/1 connection.
    static void reset_interrupted_request(void* raw_context) noexcept {
        auto& request_services = static_cast<context*>(raw_context)->runtime_services();
        try {
            request_services.reset_request({});
        } catch (...) {
            request_services.abort_connection();
        }
    }

    // A standalone router borrows the listener's context. Restore the two
    // borrowed selections as units; the same response, caches and body remain.
    class route_binding final {
    public:
        route_binding(context& value, context_route_match match) noexcept :
            context_(value),
            routing_(value.runtime_services().routing()),
            match_(std::exchange(value.request_storage_.dispatch_.match_, match)) {
            value.response_state().defer_buffered_policy(true);
        }
        route_binding(const route_binding&) = delete;
        route_binding& operator=(const route_binding&) = delete;
        ~route_binding() {
            context_.response_state().defer_buffered_policy(false);
            context_.runtime_services().routing() = routing_;
            context_.request_storage_.dispatch_.match_ = match_;
        }

    private:
        context& context_;
        context_routing_overlay routing_;
        context_route_match match_;
    };

    [[nodiscard]] static context& middleware(context& value) noexcept {
        return value;
    }
    [[nodiscard]] static const context& middleware(const context& value) noexcept {
        return value;
    }
    [[nodiscard]] static context& middleware(buffered_context& value) noexcept {
        return exchange_context(value);
    }
    [[nodiscard]] static const context& middleware(const buffered_context& value) noexcept {
        return exchange_context(value);
    }
    [[nodiscard]] static context& middleware(stream_context& value) noexcept {
        return exchange_context(value);
    }
    [[nodiscard]] static const context& middleware(const stream_context& value) noexcept {
        return exchange_context(value);
    }
    [[nodiscard]] static context& middleware(upgraded_context& value) noexcept {
        return exchange_context(value);
    }
    [[nodiscard]] static const context& middleware(const upgraded_context& value) noexcept {
        return exchange_context(value);
    }

    [[nodiscard]] static buffered_context& buffered(context& value) noexcept {
        return value.request_storage_.buffered_;
    }

    [[nodiscard]] static stream_context& stream(context& value) noexcept {
        return value.request_storage_.stream_;
    }

    [[nodiscard]] static upgraded_context make_upgraded_context(context& context_value) noexcept {
        return upgraded_context(context_value);
    }

    [[nodiscard]] static ::ruvia::capability_scope& capability_scope(context& context_value) noexcept {
        return context_value.request_storage_.operation_scope_;
    }
    [[nodiscard]] static ::ruvia::capability_scope& capability_scope(stream_context& context_value) noexcept {
        return capability_scope(exchange_context(context_value));
    }

    [[nodiscard]] static task<http_response> make_error_response(context& context_value, http_error_view info);
    [[nodiscard]] static task<void> respond_error(context& context_value, http_error_view info, response_options extra = {});
    [[nodiscard]] static task<bool> respond_error_outcome(context& context_value, http_error_view info);

    // request_exchange::file() and static_file() once the host's request
    // scope is chosen; the options are owned before the task is returned.
    [[nodiscard]] static task<http_response> file(context& context_value, file_response_options options, response_options head);
    [[nodiscard]] static task<http_response> static_file(context& context_value, const static_root_snapshot& root, static_file_response_options options, response_options head);

    // `base_entry` belongs to `root`. Select synchronously, pinning its
    // snapshot and owning the override before returning a file-backed task.
    [[nodiscard]] static task<http_response> static_file_resolved(context& context_value, const static_root_snapshot& root, const static_root_entry& base_entry, std::string_view content_type_value, static_file_selection_mode mode, http_response head);

    [[nodiscard]] static http_interim_response_output* interim_output(context& context_value) noexcept {
        return context_value.runtime_services().io().interim_output();
    }

    [[nodiscard]] static const http_request& request(const context& context_value) noexcept {
        return context_value.request_storage_.request_;
    }

    [[nodiscard]] static decoded_request_body_stream& request_body_stream(const context& context_value) noexcept {
        return context_value.request_storage_.body_stream_;
    }

    [[nodiscard]] static context_services& services(context& context_value) noexcept {
        return context_value.runtime_services();
    }

    [[nodiscard]] static const context_services& services(const context& context_value) noexcept {
        return context_value.runtime_services();
    }

    [[nodiscard]] static http_response& editor_target(context_response_editor& editor) {
        return editor.target();
    }

    [[nodiscard]] static http_response& editor_target(context_response_overrides& overrides) {
        return overrides.target();
    }

    [[nodiscard]] static std::optional<http_status_code> editor_effective_status(const context_response_editor& editor) noexcept {
        if (const auto* selected = editor.owner_->response_state().final()) {
            return selected->status();
        }
        return std::nullopt;
    }

    [[nodiscard]] static std::optional<http_status_code> editor_effective_status(const context_response_overrides& overrides) noexcept {
        if (const auto* selected = overrides.owner_->response_state().final()) {
            return selected->status();
        }
        return std::nullopt;
    }

    [[nodiscard]] static context_response_state& response_state(context& context_value) noexcept {
        return context_value.response_state();
    }

    [[nodiscard]] static bool try_before_commit_sync(context& context_value) {
        return context_value.response_state().try_before_commit_sync(context_value);
    }

    [[nodiscard]] static task<void> run_before_commit(context& context_value) {
        return context_value.response_state().run_before_commit(context_value);
    }

    [[nodiscard]] static detail::rate_limiter* rate_limiter(context& context_value) noexcept {
        return context_value.runtime_services().rate_limiter();
    }

    [[nodiscard]] static const std::optional<std::chrono::steady_clock::time_point>& rate_limit_arrival(context& context_value) noexcept {
        return context_value.runtime_services().pinned_arrival();
    }

    [[nodiscard]] static std::uintptr_t route_rate_limit_scope(const context& context_value) noexcept {
        return context_value.request_storage_.dispatch_.match_.rate_limit_scope_;
    }

    static void set_response(context& context_value, http_response&& response) {
        context_value.store_response(std::move(response));
    }

    [[nodiscard]] static const http_response_headers& handshake_headers(context& context_value) {
        auto& state = context_value.response_state();
        auto& head = state.stream_head();
        state.apply_policy(head);
        return head.headers();
    }
    [[nodiscard]] static http_response& stream_head(context& context_value) {
        return context_value.stream_head();
    }
    static void apply_response_policy(context& context_value, http_response& response) {
        context_value.response_state().apply_buffered_policy(response);
    }

    // Called by a driver right before it hands the upgrade/CONNECT handshake
    // head to the transport: from here on no HTTP response can follow, and no
    // 1xx head either -- the stream now carries the upgraded protocol. Throws,
    // before anything is written, while an interim head is still being written.
    static void commit_upgrade(context& context_value) {
        if (auto* interim = context_value.runtime_services().io().interim_output()) {
            interim->commit_final();
        }
        context_value.response_output().commit_upgrade();
    }

    [[nodiscard]] static bool output_committed(const context& context_value) noexcept {
        return context_value.response_output().committed();
    }

    static void set_error(context& context_value, std::exception_ptr exception) noexcept {
        context_value.store_error(std::move(exception));
    }

    [[nodiscard]] static bool has_response(const context& context_value) noexcept {
        return context_value.has_response();
    }

    [[nodiscard]] static http_response& response(context& context_value) {
        auto* selected = context_value.response_state().final();
        if (selected == nullptr) {
            throw std::logic_error("no selected response");
        }
        return *selected;
    }

    // The final response, for the dispatcher to return; see
    // context_response_state::take_final.
    [[nodiscard]] static http_response&& take_response(context& context_value) {
        return context_value.response_state().take_final();
    }

    [[nodiscard]] static http_response streaming_head(context& context_value) {
        return context_value.streaming_head();
    }

    [[nodiscard]] static detail::response_stream_channel& stage_stream_head(stream_context& context_value, const response_options& head) {
        return exchange_context(context_value).stage_stream_head(head);
    }

    // Both terminal sends and staged heads commit while the middleware frame is live.
    [[nodiscard]] static task<void> prepare_stream_commit(context& context_value);
    static void apply_stream_policy(context& context_value, http_response& response) {
        context_value.response_state().apply_policy(response);
    }
};

// Install the protocol facade and its restricted context as a single variant
// alternative. Unwinding always restores the already committed handshake.
template <typename session_type>
class context_upgrade_binding final {
public:
    context_upgrade_binding(context& owner, session_type& session) noexcept :
        session_(session),
        context_(context_access::make_upgraded_context(owner)),
        output_(context_access::services(owner).response_output()),
        previous_(std::exchange(output_, context_response_output(*this))) {}

    context_upgrade_binding(const context_upgrade_binding&) = delete;
    context_upgrade_binding& operator=(const context_upgrade_binding&) = delete;
    ~context_upgrade_binding() {
        output_ = previous_;
    }

    [[nodiscard]] session_type& session() const noexcept {
        return session_;
    }
    [[nodiscard]] upgraded_context& upgraded() noexcept {
        return context_;
    }

private:
    session_type& session_;
    upgraded_context context_;
    context_response_output& output_;
    context_response_output previous_;
};

[[nodiscard]] http_response make_default_error_response(http_error_view error);
[[nodiscard]] http_response make_handler_timeout_response();

// The default 404 answer for a request no route matched.
[[nodiscard]] http_response make_route_not_found_response();

// The framework's own answer to a failed request. Inbound transport failures
// propagate instead; an unmapped failure is a fault for the caller to report.
struct default_exception_response final {
    http_response response_;
    bool unexpected_;
};
[[nodiscard]] default_exception_response make_default_exception_response(const std::exception_ptr& exception);

struct error_handler_outcome final {
    http_response response_;
    bool handler_failed_{false};
};

[[nodiscard]] task<error_handler_outcome> invoke_error_handler_outcome(context& context_value, std::variant<http_error_view, std::exception_ptr> failure, http_error_handler_ref handler);
[[nodiscard]] task<http_response> invoke_error_handler(context& context_value, std::variant<http_error_view, std::exception_ptr> failure, http_error_handler_ref handler);

}  // namespace ruvia::detail
