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
class upgraded_context;
class websocket;

namespace detail {

class context_request_storage;
class context_response_output;
class context_response_state;
class response_stream_channel;
class http_field_snapshot;
struct context_access;
class context_services;

template <typename t_type>
[[nodiscard]] request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model);
template <typename t_type>
    requires(!std::is_lvalue_reference_v<t_type>)
request_state_binding<std::remove_cvref_t<t_type>> bind_validated_model(context&, t_type&&) = delete;
template <typename t_type>
[[nodiscard]] const t_type& validated_model(const context& context_value);

template <typename session_type>
[[nodiscard]] std::pair<upgraded_context&, session_type&> require_route_upgrade(context& context_value);

}  // namespace detail

// Request body reading, streaming, multipart, and trailers facet returned by
// `context::body()`.
class context_body final {
public:
    // Pull-based request body stream with on-demand flow control, lazy
    // 100-continue emission, and incremental Content-Encoding decoding.
    [[nodiscard]] body_reader& stream() const;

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
    friend class context;

    explicit context_body(context& owner) noexcept :
        owner_(&owner) {}

    context* owner_;
};

// Transport connection inspection and termination facet shared across
// `context::transport()`, `upgraded_context::transport()`, and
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
// ORIGIN/ALTSVC advertisements) available before an upgrade completes.
class http_context_transport final : public context_transport {
public:
    [[nodiscard]] task<void> inform(const http_interim_response_head& response, operation_options operation = {}) const;
    [[nodiscard]] bool push(http_request_head_view request) const;
    [[nodiscard]] bool advertise_origins(argument_list<std::string_view> origins) const;
    [[nodiscard]] bool advertise_alternative_service(std::string_view value) const;

private:
    friend class context;
    friend class request_stream;

    explicit http_context_transport(context& owner) noexcept :
        context_transport(owner) {}
};

// The host grants two independent capabilities: route post-processing and
// streaming output. A router borrowing a request never changes either grant.
template <typename host_type>
class context_response final {
    static_assert(std::is_same_v<host_type, context> || std::is_same_v<host_type, stream_context> || std::is_same_v<host_type, request_stream>);
    static constexpr bool routed = !std::is_same_v<host_type, request_stream>;
    static constexpr bool streaming = !std::is_same_v<host_type, context>;

public:
    // 路由可在提交前替换缓冲响应；原始请求回调只能选择一次。
    void set(http_response&& response) const;

    [[nodiscard]] context_response_editor edit() const noexcept
        requires routed
    {
        return context_response_editor(*owner_, context_response_editor::target_type::selected);
    }

    // 跨替换策略只在最终交付、流提交或升级握手时应用一次。
    [[nodiscard]] context_response_editor overrides() const noexcept {
        using target = context_response_editor::target_type;
        return context_response_editor(exchange(), routed ? target::policy : target::request_stream_policy);
    }

    [[nodiscard]] const http_response* current() const noexcept
        requires routed;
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
    [[nodiscard]] task<http_response> invoke_not_found() const
        requires routed;

    [[nodiscard]] task<response_send_result> send(http_response&& response, operation_options operation = {}) const
        requires streaming;
    [[nodiscard]] task<response_send_result> send_file(file_response_options options, response_options head = {}, operation_options operation = {}) const
        requires streaming;
    [[nodiscard]] response_send_progress send_progress() const noexcept
        requires streaming;
    [[nodiscard]] response_stream_head stream(response_options head = {}) const
        requires streaming;
    [[nodiscard]] response_stream_head stream_text(response_options head = {}) const
        requires streaming;
    [[nodiscard]] sse_head stream_sse(response_options head = {}) const
        requires streaming;

private:
    friend host_type;

    explicit context_response(host_type& owner) noexcept :
        owner_(&owner) {}

    [[nodiscard]] context& exchange() const noexcept {
        if constexpr (routed) {
            return *owner_;
        } else {
            return owner_->context_;
        }
    }

    host_type* owner_;
};

// Request dispatch context split into orthogonal facets:
//   - request()   : method, target, params, query, headers, cookies
//   - body()      : body stream, buffered reads, multipart, trailers
//   - response()  : response selection, edits, overrides, files, error formatting
//   - transport() : connection metadata, 1xx inform, HTTP/2 push, advertisements, abort
// Worker resources resolve through worker_services_access<context>.
// For typed model binding (`read_json`, `read_query`, ...), include `ruvia/model_binding.h`.
// For stateless response factories (`response::text`, `response::json`, ...), use `ruvia::response`.
class context : public worker_services_access<context> {
private:
    friend class buffered_context;
    friend class stream_context;
    friend class context_body;
    friend class context_transport;
    friend class http_context_transport;
    template <typename>
    friend class context_response;
    friend class request_stream;
    friend class request_stream_body;
    friend class upgraded_context;
    friend class context_response_editor;
    friend class http_client_response;
    friend class worker_services_access<context>;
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

    [[nodiscard]] context_body body() & noexcept RUVIA_LIFETIMEBOUND {
        return context_body(*this);
    }
    context_body body() && = delete;

    [[nodiscard]] context_response<context> response() & noexcept RUVIA_LIFETIMEBOUND {
        return context_response<context>(*this);
    }
    context_response<context> response() && = delete;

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

private:
    [[nodiscard]] ruvia::worker_services services() const noexcept;

    [[nodiscard]] http_response streaming_head();
    [[nodiscard]] http_response& stream_head();
    [[nodiscard]] detail::response_stream_channel& stage_stream_head(const response_options& head);
    void set_response_checked(http_response&& response);

    [[nodiscard]] task<dispatch_response> dispatch_task(std::string method, std::string target, outbound_bytes body, detail::http_field_snapshot headers, operation_options options);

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

// Only the request frame can grant either terminal capability. Neither view
// converts to the other, including when a standalone router reuses a request.
class buffered_context final : public context {
    friend class detail::context_request_storage;
    explicit buffered_context(detail::context_request_storage& storage) noexcept :
        context(storage) {}
};

class stream_context final : public context {
public:
    [[nodiscard]] context_response<stream_context> response() & noexcept RUVIA_LIFETIMEBOUND {
        return context_response<stream_context>(*this);
    }
    context_response<stream_context> response() && = delete;

private:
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

    [[nodiscard]] context_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return context_transport(*context_);
    }
    context_transport transport() && = delete;

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND;
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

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

[[nodiscard]] task<std::string_view> read_unscoped_request_body_text(context& context_value, operation_options operation);
[[nodiscard]] ::ruvia::capability_scope& context_operation_scope(context& context_value) noexcept;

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
