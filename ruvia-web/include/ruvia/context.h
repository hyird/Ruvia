#pragma once

#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context_dispatch.h"
#include "ruvia/context_request.h"
#include "ruvia/context_response.h"
#include "ruvia/http_error.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/request_exchange.h"
#include "ruvia/request_state.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class connection_info;
class context;
class upgraded_context;
class http_client_response;
class websocket;
class http_tunnel;
class body_reader;
class multipart_part;

namespace detail {

class context_request_storage;
class context_response_output;
class context_response_state;
class response_stream_channel;
class http_field_snapshot;
template <typename t_type>
[[nodiscard]] request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model);
template <typename t_type>
    requires(!std::is_lvalue_reference_v<t_type>)
request_state_binding<std::remove_cvref_t<t_type>> bind_validated_model(context&, t_type&&) = delete;
template <typename t_type>
[[nodiscard]] const t_type& validated_model(const context& context_value);

template <typename session_type>
[[nodiscard]] std::pair<upgraded_context&, session_type&> require_route_upgrade(context& context_value);

struct context_access;
class context_services;

// The schema and its recursive input constraints live in model_binding.h.
template <typename t_type>
struct request_model_reader;

template <typename t_type>
concept request_json_input = request_model_reader<t_type>::json_input;

template <typename t_type>
concept request_object_input = request_model_reader<t_type>::object_input;

}  // namespace detail

struct request_model_parse_options final {
    model_parse_options parse_{};
    http_status_code validation_error_status_{http_status::bad_request};
};

// Worker resources (worker_state<T>(), run_blocking(), env(), worker_services_access::http_client(),
// db(), redis()) resolve through worker_services_access (including standalone
// utilities like db_from_services(services) / redis_from_services(services)). Inside a
// router dispatch they see that router's worker states and clients; executors and
// clients bind this request's operation lifetime and stop_token(). The connection,
// and response builders come from request_exchange. Middleware and fallbacks
// see only this common surface; the terminal's signature selects its output.
class context : public worker_services_access<context>, public request_exchange<context> {
private:
    friend class buffered_context;
    friend class stream_context;
    friend class worker_services_access<context>;
    template <typename host_type>
    friend class request_exchange;
    template <typename host_type>
    friend class stream_response_access;
    friend class request_stream;
    friend class upgraded_context;
    friend class context_response_editor;
    friend class http_client_response;
    friend struct detail::context_access;
    template <typename t_type>
    friend request_state_binding<t_type> detail::bind_validated_model(context& context_value, const t_type& model);
    template <typename t_type>
    friend const t_type& detail::validated_model(const context& context_value);

    explicit context(detail::context_request_storage& storage) noexcept :
        request_storage_(storage) {}

protected:
    ~context() = default;

public:
    context(const context&) = delete;
    context& operator=(const context&) = delete;
    context(context&&) = delete;
    context& operator=(context&&) = delete;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_request(request_storage_);
    }
    context_request request() const&& = delete;

    // Pull-based request body stream with on-demand flow control, lazy
    // 100-continue emission, and incremental Content-Encoding decoding.
    [[nodiscard]] body_reader& body_stream() & RUVIA_LIFETIMEBOUND;

    // Pulls remaining request body bytes through body_stream(), decoding
    // Content-Encoding incrementally and caching the decoded body on the
    // context. read_body() returns an owning copy while retaining the cache.
    [[nodiscard]] task<std::string_view> read_body_text_view(operation_options operation = {}) &;
    [[nodiscard]] task<std::span<const std::byte>> read_body_bytes_view(operation_options operation = {}) &;
    [[nodiscard]] task<std::string> read_body(operation_options operation = {}) &;
    [[nodiscard]] task<void> discard_body(operation_options operation = {}) &;
    // Bounded body drain for early-rejecting middleware: drains the remaining
    // body within `operation` (default 500ms) and returns true when EOF is
    // reached. On timeout, cancellation, body limit, or decode error, leaves
    // the connection marked non-reusable (HTTP/1 closes after the response)
    // and returns false instead of propagating the drain error.
    [[nodiscard]] task<bool> discard_body_or_close(operation_options operation = {.timeout_ = timeout_duration(std::chrono::milliseconds(500))}) &;

    // Include model_binding.h for typed readers. Conditional readers leave an
    // unmatched body untouched. Only read_input selects query fields, and only
    // when the successfully decoded body is empty.
    template <detail::request_json_input t_type>
    [[nodiscard]] task<tl::expected<t_type, request_bind_error>> read_json(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] task<tl::expected<t_type, request_bind_error>> read_form(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] task<tl::expected<t_type, request_bind_error>> read_body_model(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] task<tl::expected<t_type, request_bind_error>> read_input(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_json_input t_type>
    [[nodiscard]] task<tl::expected<std::optional<t_type>, request_bind_error>> read_json_if(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] task<tl::expected<std::optional<t_type>, request_bind_error>> read_form_if(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] task<tl::expected<std::optional<t_type>, request_bind_error>> read_body_model_if(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] task<tl::expected<std::optional<t_type>, request_bind_error>> read_input_if(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <detail::request_object_input t_type>
    [[nodiscard]] tl::expected<t_type, request_bind_error> read_query(request_model_parse_options parse_options = {}) const;
    template <detail::request_object_input t_type>
    [[nodiscard]] tl::expected<t_type, request_bind_error> read_params(request_model_parse_options parse_options = {}) const;
    template <detail::request_object_input t_type>
    [[nodiscard]] tl::expected<t_type, request_bind_error> read_headers(request_model_parse_options parse_options = {}) const;
    template <detail::request_object_input t_type>
    [[nodiscard]] tl::expected<t_type, request_bind_error> read_cookies(request_model_parse_options parse_options = {}) const;

    // Buffered multipart body reader; decodes supported Content-Encoding.
    // Streamed alternatives are body_stream() and multipart_stream().
    [[nodiscard]] task<std::vector<multipart_part>> read_multipart(operation_options operation = {}) &;

    // The exception that failed the current middleware/handler dispatch, or
    // null. Distinct from error_response(status) / error_response(http_error_view)
    // which constructs an error response.
    [[nodiscard]] std::exception_ptr exception() const noexcept;

    // Typed request-scoped state bindings shared across middleware -> handler.
    //
    //   task<void> invoke(context& c, next& next_value) {
    //       const auto binding = c.state().bind(user);
    //       co_await next_value();                      // handler sees it
    //   }                                               // unbound here
    //
    // Hand-bound state never satisfies a validated route handler argument.
    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND;
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    // Re-enter the immutable route table on this worker. Authentication,
    // validation and middleware run in a fresh request context.
    [[nodiscard]] task<dispatch_response> dispatch(dispatch_options options) &;
    [[nodiscard]] bool is_subrequest() const noexcept;

    // Builds a request path from a registered route pattern; the pattern is
    // the route's identity: c.url_for("/users/:id", {"42"}) -> "/users/42".
    // ":name" values are percent-encoded path segments and must be non-empty;
    // the value for a trailing "*" keeps its slashes and may be empty. The
    // result never starts with "//" and never carries a "." or ".." segment.
    // Throws std::invalid_argument for an unregistered pattern, a value-count
    // mismatch, a "."/".." segment, a pattern starting with an empty segment,
    // or a "*" value the route cannot capture back (one holding '\', or
    // starting with '/' at the root), and std::logic_error when the context
    // carries no route table (for example a hand-built test context).
    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const;

    // 明确后处理已 respond 的缓冲响应；尚无响应或已提交时修改抛 logic_error。
    // 字段只属于当前响应，下一次替换不继承；跨替换字段显式写入 response_overrides()。
    [[nodiscard]] context_response_editor edit_response() & noexcept {
        return context_response_editor(*this, context_response_editor::target_type::selected);
    }

    // 只读观察已选择的缓冲响应（不包含尚待应用的 response_overrides）；没有响应则为 nullptr。
    [[nodiscard]] const http_response* response() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_response* response() const&& = delete;

    [[nodiscard]] bool committed() const noexcept;
    // 将独立响应移入 context；替换丢弃旧响应全部字段。
    // next() 在 respond() 后启动是控制流错误；已提交后不得替换。
    void respond(http_response&& response) &;

    [[nodiscard]] task<http_response> invoke_not_found() &;

private:
    [[nodiscard]] ruvia::worker_services services() const noexcept;
    [[nodiscard]] context& exchange_context() noexcept {
        return *this;
    }
    [[nodiscard]] const context& exchange_context() const noexcept {
        return *this;
    }

    [[nodiscard]] http_response streaming_head();
    // The head a stream commit or upgrade sends; throws once committed.
    [[nodiscard]] http_response& stream_head();
    [[nodiscard]] detail::response_stream_channel& stage_stream_head(const response_options& head);

    [[nodiscard]] task<http_response> not_found_task();
    [[nodiscard]] task<dispatch_response> dispatch_task(std::string method, std::string target, outbound_bytes body, detail::http_field_snapshot headers, operation_options options);

    [[nodiscard]] detail::context_services& runtime_services() noexcept;
    [[nodiscard]] const detail::context_services& runtime_services() const noexcept;
    void store_response(http_response&& response);
    void store_error(std::exception_ptr exception) noexcept;
    [[nodiscard]] bool has_response() const noexcept;

    // All request views borrow one pinned frame and its cancellation scope.
    detail::context_request_storage& request_storage_;
    [[nodiscard]] ::ruvia::capability_scope& operation_scope() const noexcept;

    [[nodiscard]] detail::context_response_output& response_output() noexcept;
    [[nodiscard]] const detail::context_response_output& response_output() const noexcept;
    [[nodiscard]] detail::context_response_state& response_state() noexcept;
    [[nodiscard]] const detail::context_response_state& response_state() const noexcept;
    [[nodiscard]] detail::request_bindings& request_bindings() noexcept;
    [[nodiscard]] const detail::request_bindings& request_bindings() const noexcept;
};

// Only the request frame can grant either terminal capability. Neither view
// converts to the other, including when a standalone router reuses a request.
class buffered_context final : public context {
    friend class detail::context_request_storage;
    explicit buffered_context(detail::context_request_storage& storage) noexcept :
        context(storage) {}
};

class stream_context final : public context, public stream_response_access<stream_context> {
    friend class detail::context_request_storage;
    explicit stream_context(detail::context_request_storage& storage) noexcept :
        context(storage) {}
};

// Orthogonal request context for negotiated WebSocket and CONNECT / Extended
// CONNECT tunnel route handlers:
//   `(upgraded_context&, websocket&, const Models&...) -> task<void>`
//   `(upgraded_context&, http_tunnel&, const Models&...) -> task<void>`
class upgraded_context final : public worker_services_access<upgraded_context> {
public:
    upgraded_context(const upgraded_context&) = delete;
    upgraded_context& operator=(const upgraded_context&) = delete;
    upgraded_context(upgraded_context&&) = delete;
    upgraded_context& operator=(upgraded_context&&) = delete;
    ~upgraded_context() = default;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->request();
    }
    context_request request() const&& = delete;

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND;
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

    [[nodiscard]] const connection_info& connection() const& noexcept RUVIA_LIFETIMEBOUND;
    const connection_info& connection() const&& = delete;
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept;
    void abort_connection() noexcept;
    [[nodiscard]] bool early_data() const noexcept;
    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const;

private:
    friend class worker_services_access<upgraded_context>;
    friend struct detail::context_access;

    explicit upgraded_context(context& context_value) noexcept :
        context_(&context_value) {}

    [[nodiscard]] ruvia::worker_services services() const noexcept;

    context* context_;
};

namespace detail {

[[nodiscard]] task<tl::expected<std::string_view, request_bind_error>> try_read_unscoped_request_body_text(context& context_value, operation_options operation);
[[nodiscard]] task<std::string_view> read_unscoped_request_body_text(context& context_value, operation_options operation);

template <typename t_type>
inline request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model) {
    return context_value.request_bindings().bind_validated(model);
}

template <typename t_type>
[[nodiscard]] inline const t_type& validated_model(const context& context_value) {
    return context_value.request_bindings().template get_validated<t_type>();
}

}  // namespace detail

}  // namespace ruvia
