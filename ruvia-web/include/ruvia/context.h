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
#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/request_state.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class body_reader;
class buffered_context;
class buffered_context_response;
class connection_info;
class context;
class http_client_response;
struct http_request_head_view;
class http_tunnel;
class multipart_part;
class multipart_reader;
class request_stream;
class response_stream_head;
class sse_head;
class static_root_snapshot;
class stream_context;
class stream_context_response;
class upgraded_context;
class websocket;
enum class http2_error_code : std::uint32_t;
enum class http3_error_code : std::uint64_t;

enum class request_body_framing : std::uint8_t {
    none,
    known_length,
    chunked,
    multiplexed,
};

// 初始协议计划的快照；读取正文不会改变这些字段。
struct request_body_state final {
    request_body_framing framing_{request_body_framing::none};
    std::optional<std::uint64_t> content_length_{};
    // HTTP/1 与服务器合成的 push 请求不适用；HTTP/3 表示初始 HEADERS 随 FIN 结束流。
    std::optional<bool> initial_end_stream_{};
};

namespace detail {

class context_request_storage;
class context_response_output;
class context_response_state;
class response_stream_channel;
class http_field_snapshot;
struct context_access;
struct context_router_binding;
class context_services;

[[nodiscard]] inline context& exchange_context(context& context_value) noexcept {
    return context_value;
}
[[nodiscard]] inline const context& exchange_context(const context& context_value) noexcept {
    return context_value;
}
[[nodiscard]] context& exchange_context(buffered_context& context_value) noexcept;
[[nodiscard]] const context& exchange_context(const buffered_context& context_value) noexcept;
[[nodiscard]] context& exchange_context(stream_context& context_value) noexcept;
[[nodiscard]] const context& exchange_context(const stream_context& context_value) noexcept;
[[nodiscard]] context& exchange_context(upgraded_context& context_value) noexcept;
[[nodiscard]] const context& exchange_context(const upgraded_context& context_value) noexcept;

template <typename t_type>
[[nodiscard]] request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model);
template <typename t_type>
    requires(!std::is_lvalue_reference_v<t_type>)
request_state_binding<std::remove_cvref_t<t_type>> bind_validated_model(context&, t_type&&) = delete;
template <typename t_type>
[[nodiscard]] const t_type& validated_model(const context& context_value);
template <typename t_type>
[[nodiscard]] const t_type& validated_model(const buffered_context& context_value);
template <typename t_type>
[[nodiscard]] const t_type& validated_model(const stream_context& context_value);

template <typename session_type>
[[nodiscard]] std::pair<upgraded_context&, session_type&> require_route_upgrade(context& context_value);
template <typename session_type>
[[nodiscard]] std::pair<upgraded_context&, session_type&> require_route_upgrade(stream_context& context_value);

}  // namespace detail

// Request body reading, streaming, multipart, and trailers facet returned by
// `context::body()`, `buffered_context::body()`, `stream_context::body()`,
// and `request_stream::body()`.
class context_body final {
public:
    // Pull-based request body stream with on-demand flow control, lazy
    // 100-continue emission, and incremental Content-Encoding decoding.
    // Throws std::logic_error for a tunnel request, whose bytes belong to
    // accept_tunnel().
    [[nodiscard]] body_reader& stream() const;

    // Initial protocol body framing snapshot; reading content does not alter it.
    [[nodiscard]] request_body_state state() const noexcept;

    // Pulls remaining request body bytes through stream(), decoding
    // Content-Encoding incrementally and caching the decoded body on the
    // context. read_string() returns an owning copy while retaining the cache.
    [[nodiscard]] task<std::string_view> read_text(operation_options operation = {}) const;
    [[nodiscard]] task<std::span<const std::byte>> read_bytes(operation_options operation = {}) const;
    [[nodiscard]] task<std::string> read_string(operation_options operation = {}) const;
    [[nodiscard]] task<void> discard(operation_options operation = {}) const;
    // Bounded body drain for early-rejecting middleware: drains the remaining
    // body within `operation` (default 500ms) and returns true when EOF is
    // reached. On timeout, cancellation, body limit, or decode error, leaves
    // the connection marked non-reusable (HTTP/1 closes after the response)
    // and returns false instead of propagating the drain error.
    [[nodiscard]] task<bool> discard_or_close(operation_options operation = {.timeout_ = timeout_duration(std::chrono::milliseconds(500))}) const;

    // Buffered multipart body reader; decodes supported Content-Encoding.
    [[nodiscard]] task<std::vector<multipart_part>> multipart(operation_options operation = {}) const;
    // Parses stream() as multipart while it arrives. Decodes no content coding:
    // a coded body is refused with 415 and an invalid Content-Encoding with 400.
    [[nodiscard]] multipart_reader multipart_stream() const;

    // Read after stream() reaches EOF to observe the complete terminal section.
    // Trailers never replace initial headers or change route selection.
    [[nodiscard]] const http_header_block& trailers() const noexcept;
    [[nodiscard]] std::optional<std::string_view> trailer(std::string_view name) const noexcept;
    [[nodiscard]] http_unique_field_lookup unique_trailer(std::string_view name) const noexcept;

private:
    friend class buffered_context;
    friend class context;
    friend class request_stream;
    friend class stream_context;

    explicit context_body(context& owner, bool tunnel_request = false) noexcept :
        owner_(&owner),
        tunnel_request_(tunnel_request) {}

    void require_non_tunnel() const;

    context* owner_;
    bool tunnel_request_{false};
};

// Transport connection inspection and termination facet shared across
// `context::transport()`, `buffered_context::transport()`,
// `stream_context::transport()`, `upgraded_context::transport()`, and
// `request_stream::transport()`.
class context_transport {
public:
    [[nodiscard]] const connection_info& connection() const noexcept;
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept;
    [[nodiscard]] bool early_data() const noexcept;
    // Closes the entire transport immediately, including every HTTP/2 or
    // HTTP/3 stream; other in-flight requests on it are cancelled too.
    void abort() const noexcept;

protected:
    friend class upgraded_context;

    explicit context_transport(context& owner) noexcept :
        owner_(&owner) {}

    context* owner_;
};

// HTTP-phase transport controls (1xx interim responses, HTTP/2 push,
// ORIGIN/ALTSVC advertisements, and per-stream reset) available before an
// upgrade completes.
class http_context_transport final : public context_transport {
public:
    // Both forms snapshot the fields immediately. A rejected head leaves the
    // exchange available for another interim head or a final response.
    [[nodiscard]] task<tl::expected<void, http_response_head_error>> try_inform(const http_interim_response_head& response, operation_options operation = {}) const;
    [[nodiscard]] task<void> inform(const http_interim_response_head& response, operation_options operation = {}) const;
    [[nodiscard]] bool push(http_request_head_view request) const;
    [[nodiscard]] bool advertise_origins(argument_list<std::string_view> origins) const;
    [[nodiscard]] bool advertise_alternative_service(std::string_view value) const;

    // 终结当前请求；HTTP/2、HTTP/3 只重置本流，HTTP/1 关闭连接。
    void reset_stream() const;
    void reset_stream(http2_error_code error) const;
    void reset_stream(http3_error_code error) const;

private:
    friend class buffered_context;
    friend class context;
    friend class request_stream;
    friend class stream_context;

    explicit http_context_transport(context& owner) noexcept :
        context_transport(owner) {}
};

// Response selection, editing, override policies, files, and error/not-found
// formatting facet returned by middleware `context::response()`.
class context_response final {
public:
    // 路由可在提交前替换缓冲响应；原始请求回调只能选择一次。
    void set(http_response&& response) const;

    // 明确后处理已 set() 的缓冲响应；尚无响应或已提交时修改抛 logic_error。
    [[nodiscard]] context_response_editor edit() const noexcept {
        return context_response_editor(*owner_);
    }

    // 显式跨替换头/优先级/Cookie 覆盖策略，只在最终交付/stream commit/升级握手时应用一次，也覆盖错误响应。
    [[nodiscard]] context_response_overrides overrides() const noexcept {
        return context_response_overrides(*owner_);
    }

    [[nodiscard]] const http_response* current() const noexcept;
    [[nodiscard]] bool committed() const noexcept;

    [[nodiscard]] task<http_response> file(file_response_options options, response_options head = {}) const;
    [[nodiscard]] task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) const;
    task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) const = delete;

    [[nodiscard]] task<http_response> invoke_error(http_status_code status, response_options extra = {}) const {
        return invoke_error(http_error_view{.status_ = status}, extra);
    }
    [[nodiscard]] task<http_response> invoke_error(http_error_view info, response_options extra = {}) const;
    [[nodiscard]] task<void> respond_error(http_status_code status, response_options extra = {}) const {
        return respond_error(http_error_view{.status_ = status}, extra);
    }
    [[nodiscard]] task<void> respond_error(http_error_view info, response_options extra = {}) const;
    [[nodiscard]] task<http_response> invoke_not_found() const;
    [[nodiscard]] task<void> respond_not_found() const;

private:
    friend class context;

    explicit context_response(context& owner) noexcept :
        owner_(&owner) {}

    context* owner_;
};

// Response helper facet returned by `buffered_context::response()`. Buffered
// route handlers return their `http_response` directly instead of mutating a
// middleware slot, so `set()`/`edit()`/`current()`/`respond_error()` are absent.
class buffered_context_response final {
public:
    [[nodiscard]] context_response_overrides overrides() const noexcept {
        return context_response_overrides(*owner_);
    }

    [[nodiscard]] task<http_response> file(file_response_options options, response_options head = {}) const;
    [[nodiscard]] task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) const;
    task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) const = delete;

    [[nodiscard]] task<http_response> invoke_error(http_status_code status, response_options extra = {}) const;
    [[nodiscard]] task<http_response> invoke_error(http_error_view info, response_options extra = {}) const;
    [[nodiscard]] task<http_response> invoke_not_found() const;

private:
    friend class buffered_context;

    explicit buffered_context_response(context& owner) noexcept :
        owner_(&owner) {}

    context* owner_;
};

// Streaming response facet returned by `stream_context::response()`, providing
// direct send, file/static-file send, streamed body, and SSE commitment.
class stream_context_response final {
public:
    [[nodiscard]] context_response_overrides overrides() const noexcept {
        return context_response_overrides(*owner_);
    }
    [[nodiscard]] bool committed() const noexcept;

    [[nodiscard]] task<http_response> file(file_response_options options, response_options head = {}) const;
    [[nodiscard]] task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) const;
    task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) const = delete;

    [[nodiscard]] task<response_send_result> send(http_response&& response, operation_options operation = {}) const;
    [[nodiscard]] task<response_send_result> send_file(file_response_options options, response_options head = {}, operation_options operation = {}) const;
    [[nodiscard]] task<response_send_result> send_static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}, operation_options operation = {}) const;
    task<response_send_result> send_static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}, operation_options = {}) const = delete;
    [[nodiscard]] response_send_progress send_progress() const noexcept;
    [[nodiscard]] response_stream_head stream(response_options head = {}) const;
    [[nodiscard]] response_stream_head stream_text(response_options head = {}) const;
    [[nodiscard]] sse_head stream_sse(response_options head = {}) const;

    [[nodiscard]] task<http_response> invoke_error(http_status_code status, response_options extra = {}) const;
    [[nodiscard]] task<http_response> invoke_error(http_error_view info, response_options extra = {}) const;
    [[nodiscard]] task<http_response> invoke_not_found() const;

private:
    friend class stream_context;

    explicit stream_context_response(context& owner) noexcept :
        owner_(&owner) {}

    context* owner_;
};

// Middleware request dispatch context split into orthogonal facets:
//   - request()   : method, target, params, query, headers, cookies
//   - body()      : body stream, buffered reads, multipart, trailers
//   - response()  : response selection, edits, overrides, files, error formatting
//   - transport() : connection metadata, 1xx inform, HTTP/2 push, advertisements, reset, abort
// Worker resources resolve through worker_services_access<context>.
// For typed model binding (`read_json`, `read_query`, ...), include `ruvia/model_binding.h`.
// For stateless response factories (`response::text`, `response::json`, ...), use `ruvia::response`.
class context final : public worker_services_access<context> {
private:
    friend class buffered_context;
    friend class buffered_context_response;
    friend class stream_context;
    friend class stream_context_response;
    friend class context_body;
    friend class context_transport;
    friend class http_context_transport;
    friend class context_response;
    friend class request_stream;
    friend class request_stream_response;
    friend class upgraded_context;
    friend class context_response_editor;
    friend class context_response_overrides;
    friend class http_client_response;
    friend class worker_services_access<context>;
    friend class detail::context_request_storage;
    friend struct detail::context_access;
    template <typename t_type>
    friend request_state_binding<t_type> detail::bind_validated_model(context& context_value, const t_type& model);
    template <typename t_type>
    friend const t_type& detail::validated_model(const context& context_value);

    explicit context(detail::context_request_storage& storage) noexcept :
        request_storage_(storage) {}

public:
    ~context() = default;
    context(const context&) = delete;
    context& operator=(const context&) = delete;
    context(context&&) = delete;
    context& operator=(context&&) = delete;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_request(request_storage_);
    }
    context_request request() const&& = delete;

    [[nodiscard]] context_body body() & noexcept RUVIA_LIFETIMEBOUND {
        return context_body(*this);
    }
    context_body body() && = delete;

    [[nodiscard]] context_response response() & noexcept RUVIA_LIFETIMEBOUND {
        return context_response(*this);
    }
    context_response response() && = delete;

    [[nodiscard]] http_context_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return http_context_transport(*this);
    }
    http_context_transport transport() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

    [[nodiscard]] std::exception_ptr exception() const noexcept;

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND;
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    // Re-enter the immutable route table on this worker.
    [[nodiscard]] task<dispatch_response> dispatch(dispatch_options options) &;
    [[nodiscard]] bool is_subrequest() const noexcept;

    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const;

    // Attaches a bounded key/value attribute to this request's access_log_record.
    void set_log_attribute(std::string_view key, std::string_view value);

private:
    [[nodiscard]] ruvia::worker_services services() const noexcept;

    [[nodiscard]] http_response streaming_head();
    [[nodiscard]] http_response& stream_head();
    [[nodiscard]] detail::response_stream_channel& stage_stream_head(const response_options& head);
    void set_response_checked(http_response&& response);

    [[nodiscard]] task<dispatch_response> dispatch_task(detail::context_router_binding binding, std::string method, std::string target, outbound_bytes body, detail::http_field_snapshot headers, operation_deadline parent_deadline, operation_options options);

    [[nodiscard]] detail::context_services& runtime_services() noexcept;
    [[nodiscard]] const detail::context_services& runtime_services() const noexcept;
    void store_response(http_response&& response);
    void store_error(std::exception_ptr exception) noexcept;
    [[nodiscard]] bool has_response() const noexcept;

    detail::context_request_storage& request_storage_;
    [[nodiscard]] ::ruvia::capability_scope& operation_scope() const noexcept;

    [[nodiscard]] detail::context_response_output& response_output() noexcept;
    [[nodiscard]] const detail::context_response_output& response_output() const noexcept;
    [[nodiscard]] detail::context_response_state& response_state() noexcept;
    [[nodiscard]] const detail::context_response_state& response_state() const noexcept;
    [[nodiscard]] detail::request_bindings& request_bindings() noexcept;
    [[nodiscard]] const detail::request_bindings& request_bindings() const noexcept;
};

// Orthogonal request context for buffered HTTP route handlers returning
// `http_response` / `task<http_response>` / JSON models. Shares value facets
// with `context` without inheriting middleware response-slot mutators.
class buffered_context final : public worker_services_access<buffered_context> {
public:
    buffered_context(const buffered_context&) = delete;
    buffered_context& operator=(const buffered_context&) = delete;
    buffered_context(buffered_context&&) = delete;
    buffered_context& operator=(buffered_context&&) = delete;
    ~buffered_context() = default;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->request();
    }
    context_request request() const&& = delete;

    [[nodiscard]] context_body body() & noexcept RUVIA_LIFETIMEBOUND {
        return context_body(*context_);
    }
    context_body body() && = delete;

    [[nodiscard]] buffered_context_response response() & noexcept RUVIA_LIFETIMEBOUND {
        return buffered_context_response(*context_);
    }
    buffered_context_response response() && = delete;

    [[nodiscard]] http_context_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return http_context_transport(*context_);
    }
    http_context_transport transport() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->worker();
    }
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept {
        return context_->stop_token();
    }
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept {
        return context_->worker_stop_token();
    }

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND {
        return context_->state();
    }
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->state();
    }
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    [[nodiscard]] task<dispatch_response> dispatch(dispatch_options options) & {
        return context_->dispatch(std::move(options));
    }
    [[nodiscard]] bool is_subrequest() const noexcept {
        return context_->is_subrequest();
    }

    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const {
        return context_->url_for(pattern, values.span());
    }

    void set_log_attribute(std::string_view key, std::string_view value) {
        context_->set_log_attribute(key, value);
    }

private:
    friend class worker_services_access<buffered_context>;
    friend class detail::context_request_storage;
    friend struct detail::context_access;
    friend context& detail::exchange_context(buffered_context&) noexcept;
    friend const context& detail::exchange_context(const buffered_context&) noexcept;

    explicit buffered_context(context& context_value) noexcept :
        context_(&context_value) {}

    [[nodiscard]] ruvia::worker_services services() const noexcept {
        return context_->services();
    }

    context* context_;
};

// Orthogonal request context for streaming HTTP route handlers returning
// `void` / `task<void>`. Exposes streaming/direct-send response operations
// without inheriting or hiding `context::response()`.
class stream_context final : public worker_services_access<stream_context> {
public:
    stream_context(const stream_context&) = delete;
    stream_context& operator=(const stream_context&) = delete;
    stream_context(stream_context&&) = delete;
    stream_context& operator=(stream_context&&) = delete;
    ~stream_context() = default;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->request();
    }
    context_request request() const&& = delete;

    [[nodiscard]] context_body body() & noexcept RUVIA_LIFETIMEBOUND {
        return context_body(*context_);
    }
    context_body body() && = delete;

    [[nodiscard]] stream_context_response response() & noexcept RUVIA_LIFETIMEBOUND {
        return stream_context_response(*context_);
    }
    stream_context_response response() && = delete;

    [[nodiscard]] http_context_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return http_context_transport(*context_);
    }
    http_context_transport transport() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->worker();
    }
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept {
        return context_->stop_token();
    }
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept {
        return context_->worker_stop_token();
    }

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND {
        return context_->state();
    }
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->state();
    }
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    [[nodiscard]] task<dispatch_response> dispatch(dispatch_options options) & {
        return context_->dispatch(std::move(options));
    }
    [[nodiscard]] bool is_subrequest() const noexcept {
        return context_->is_subrequest();
    }

    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const {
        return context_->url_for(pattern, values.span());
    }

    void set_log_attribute(std::string_view key, std::string_view value) {
        context_->set_log_attribute(key, value);
    }

private:
    friend class worker_services_access<stream_context>;
    friend class request_stream;
    friend class http_client_response;
    friend class detail::context_request_storage;
    friend struct detail::context_access;
    friend context& detail::exchange_context(stream_context&) noexcept;
    friend const context& detail::exchange_context(const stream_context&) noexcept;

    explicit stream_context(context& context_value) noexcept :
        context_(&context_value) {}

    [[nodiscard]] ruvia::worker_services services() const noexcept {
        return context_->services();
    }

    context* context_;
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

    [[nodiscard]] context_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return context_transport(*context_);
    }
    context_transport transport() && = delete;

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND {
        return context_->state();
    }
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->state();
    }
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_->worker();
    }
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept {
        return context_->stop_token();
    }
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept {
        return context_->worker_stop_token();
    }

    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const {
        return context_->url_for(pattern, values.span());
    }

    void set_log_attribute(std::string_view key, std::string_view value) {
        context_->set_log_attribute(key, value);
    }

private:
    friend class worker_services_access<upgraded_context>;
    friend struct detail::context_access;
    friend context& detail::exchange_context(upgraded_context&) noexcept;
    friend const context& detail::exchange_context(const upgraded_context&) noexcept;

    explicit upgraded_context(context& context_value) noexcept :
        context_(&context_value) {}

    [[nodiscard]] ruvia::worker_services services() const noexcept {
        return context_->services();
    }

    context* context_;
};

namespace detail {

[[nodiscard]] inline context& exchange_context(buffered_context& context_value) noexcept {
    return *context_value.context_;
}
[[nodiscard]] inline const context& exchange_context(const buffered_context& context_value) noexcept {
    return *context_value.context_;
}
[[nodiscard]] inline context& exchange_context(stream_context& context_value) noexcept {
    return *context_value.context_;
}
[[nodiscard]] inline const context& exchange_context(const stream_context& context_value) noexcept {
    return *context_value.context_;
}
[[nodiscard]] inline context& exchange_context(upgraded_context& context_value) noexcept {
    return *context_value.context_;
}
[[nodiscard]] inline const context& exchange_context(const upgraded_context& context_value) noexcept {
    return *context_value.context_;
}

[[nodiscard]] task<std::string_view> read_unscoped_request_body_text(context& context_value, operation_options operation);
[[nodiscard]] ::ruvia::capability_scope& context_operation_scope(context& context_value) noexcept;
[[nodiscard]] inline ::ruvia::capability_scope& context_operation_scope(buffered_context& context_value) noexcept {
    return context_operation_scope(exchange_context(context_value));
}
[[nodiscard]] inline ::ruvia::capability_scope& context_operation_scope(stream_context& context_value) noexcept {
    return context_operation_scope(exchange_context(context_value));
}

template <typename t_type>
inline request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model) {
    return context_value.request_bindings().bind_validated(model);
}

template <typename t_type>
[[nodiscard]] inline const t_type& validated_model(const context& context_value) {
    return context_value.request_bindings().template get_validated<t_type>();
}

template <typename t_type>
[[nodiscard]] inline const t_type& validated_model(const buffered_context& context_value) {
    return validated_model<t_type>(exchange_context(context_value));
}

template <typename t_type>
[[nodiscard]] inline const t_type& validated_model(const stream_context& context_value) {
    return validated_model<t_type>(exchange_context(context_value));
}

template <typename session_type>
[[nodiscard]] inline std::pair<upgraded_context&, session_type&> require_route_upgrade(stream_context& context_value) {
    return require_route_upgrade<session_type>(exchange_context(context_value));
}

}  // namespace detail

}  // namespace ruvia
