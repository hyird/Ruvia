#pragma once

#include <concepts>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/context_response.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class connection_info;
class context;
struct http_request_head_view;
class multipart_reader;
class response_stream_head;
class sse_head;
class static_root_snapshot;

// Only streaming terminals can commit a final response during dispatch.
// Keep these names out of the common context, including in requires-expressions.
template <typename host_type>
class stream_response_access {
public:
    // 一次性发送完整响应，等待本地写出（非对端确认）。与流写入共用输出通道；
    // 提交后不能再选响应。超时或停止中断本请求，传输失败不返回成功计数。
    [[nodiscard]] task<response_send_result> send(http_response&& response, operation_options operation = {}) &;
    // 和 file() 一样在调用点拥有化参数；打开文件及发送都在启动后执行。
    [[nodiscard]] task<response_send_result> send_file(file_response_options options, response_options head = {}, operation_options operation = {}) &;

    // 同一 Worker 可在等待期间及失败后读取；只计本地传输确认的编码后正文。
    [[nodiscard]] response_send_progress send_progress() const noexcept;

    // 暂存流头，选项验证失败不改动已暂存的头。提交后不可重取流头。
    // request_stream 可用它拒绝隧道请求；成功的 CONNECT 或 101 必须改用 accept。
    [[nodiscard]] response_stream_head stream(response_options head = {}) &;

    // Sends text/plain; charset=UTF-8 and X-Content-Type-Options: nosniff,
    // like text(): a Content-Type or X-Content-Type-Options in `head` is kept.
    [[nodiscard]] response_stream_head stream_text(response_options head = {}) &;

    // Content-Type is text/event-stream; one in `head` throws
    // std::invalid_argument. Cache-Control defaults to no-cache.
    [[nodiscard]] sse_head stream_sse(response_options head = {}) &;

private:
    friend host_type;
    stream_response_access() = default;
    stream_response_access(const stream_response_access&) = delete;
    stream_response_access& operator=(const stream_response_access&) = delete;
};

// Shared by context and request_stream. Each host adds respond() and
// body_stream(), whose preconditions differ.
template <typename host_type>
class request_exchange {
public:
    // Sends a bodyless 1xx head before the final response. Fields are copied
    // before return; the operation and its storage retire on the owning worker.
    // Output is linear when started. Unstarted operations may coexist and do not
    // block the final response; starting one after the final head commits throws.
    // A failed write throws std::system_error, which is not routed through
    // on_error: the connection ends. A timeout or stop in `operation` resets
    // the request (HTTP/2, HTTP/3: the stream; HTTP/1: the connection) and
    // throws std::system_error (timed_out or operation_canceled); a stop
    // requested before the operation starts sends nothing.
    [[nodiscard]] task<void> inform(const http_interim_response_head& response, operation_options operation = {}) &;

    // Queues a promised request on this HTTP/2 connection. False means the
    // peer disabled push or its stream capacity cannot admit the promise.
    [[nodiscard]] bool push(http_request_head_view request);
    // Connection-scoped ORIGIN (HTTP/2 and HTTP/3, requires TLS) and ALTSVC
    // (HTTP/2) advertisements. False means the connection/peer cannot admit the
    // advertisement; malformed inputs still throw.
    [[nodiscard]] bool advertise_origins(argument_list<std::string_view> origins);
    [[nodiscard]] bool advertise_alternative_service(std::string_view value);
    [[nodiscard]] bool early_data() const noexcept;

    // Connection metadata borrows this request's transport state.
    // connection_info::connection_id() names the connection.
    [[nodiscard]] const connection_info& connection() const& noexcept RUVIA_LIFETIMEBOUND;
    const connection_info& connection() const&& = delete;
    // Copies shared ownership of the state returned by connection_open_.
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept;
    // Closes the entire transport immediately, including every HTTP/2 or
    // HTTP/3 stream; other in-flight requests on it are cancelled too. In a
    // request_stream callback this is a terminal choice: no response is
    // required afterwards, and a later callback exception is still reported.
    // A virtual test connection has no transport to close.
    void abort_connection() noexcept;

    // Borrowed for this request. Copy the returned handle when it must outlive
    // the handler; the copy owns a terminal-safe dispatcher endpoint.
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    // Observes worker shutdown (application::request_stop() closes every connection
    // at once, with no drain phase), handler deadline expiry and explicit
    // subrequest cancellation. http_client(), db(), redis() and run_blocking() bind this
    // token automatically. Explicit operation tokens are combined with it.
    //
    // Cancellation is cooperative: framework waits, including streaming sleep(),
    // observe this token; CPU work and raw Asio waits without it are not preempted.
    // Connection phase timeouts close the socket independently.
    //
    // 流式响应（stream()/stream_sse()）的 token 还观察客户端离开：HTTP/1 请求体
    // 完整消费后对端 FIN/RST 或写失败，HTTP/2 本流 RST_STREAM 或连接终止。
    // 缓冲响应路由不监测读侧终止。request_stream 回调中，非隧道请求被客户端
    // 放弃（HTTP/2、HTTP/3 流被重置）同样触发。
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    // Observes only worker shutdown (never single-request client disconnect or
    // subrequest cancellation), for shared background work such as single-flight
    // cache refresh.
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

    // Read after body_stream() reaches EOF to observe the complete terminal
    // section. The results borrow this exchange. Trailers never replace
    // initial headers or change route selection.
    [[nodiscard]] const http_header_block& trailers() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_header_block& trailers() const&& = delete;
    [[nodiscard]] std::optional<std::string_view> trailer(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> trailer(std::string_view) const&& = delete;
    [[nodiscard]] http_unique_field_lookup unique_trailer(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup unique_trailer(std::string_view) const&& = delete;

    // Parses body_stream() as multipart while it arrives. Decodes no content
    // coding: a coded body is refused with 415 and an invalid
    // Content-Encoding field with 400.
    [[nodiscard]] multipart_reader multipart_stream() &;

    // 显式跨替换策略，只在最终交付/stream commit/升级握手时应用一次，也覆盖
    // error_response() / respond_error() 与抛出的错误；builder 不继承它。在 next() 前写入的 header 覆盖
    // handler 的同名字段。header/cookie 覆盖同名或同 cookie 身份的响应字段；
    // append 保留重复语义。
    // 警告：显式 response_overrides().status() 也覆盖错误响应；默认不强制任何状态。
    // context::response() 观察的是尚未应用 response_overrides 的选定响应，不是最终 wire head。
    // 提交后任何修改均抛 logic_error。
    [[nodiscard]] context_response_editor response_overrides() & noexcept;

    // Body builders copy views, keep shared_bytes alive, take owned buffers
    // and borrow static_text without copying. The trailing
    // response_options set status, header lines, cookies and priority of the
    // built response. Hand the result to respond() or send(), or return it
    // from a buffered route handler.
    [[nodiscard]] http_response response_body(response_options options = {}) const;
    [[nodiscard]] http_response response_body(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response response_body(static_text body, response_options options = {}) const;
    template <std::same_as<response_body_sequence> sequence_type>
    [[nodiscard]] http_response response_body(sequence_type&& body, response_options options = {}) const {
        auto response = response_body(options);
        response.body(std::move(body));
        return response;
    }

    // text/plain; charset=UTF-8 with X-Content-Type-Options: nosniff, like
    // stream_text(); a Content-Type or X-Content-Type-Options in options is kept.
    [[nodiscard]] http_response text(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response text(static_text body, response_options options = {}) const;

    template <json_serializable t_type>
    [[nodiscard]] http_response json(const t_type& value, response_options options = {}) const {
        return json_serialized(detail::serialize_json_value(value), options);
    }
    [[nodiscard]] http_response json_raw(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response json_raw(static_text body, response_options options = {}) const;

    [[nodiscard]] http_response html(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response html(static_text body, response_options options = {}) const;
    // The status comes from `options`; extra.status_ or a Location in
    // extra.headers_ throws std::invalid_argument.
    [[nodiscard]] http_response redirect(redirect_response_options options, response_options extra = {}) const;

    // The status and Content-Type come from `info`; extra.status_ or a
    // Content-Type in extra.headers_ throws std::invalid_argument.
    [[nodiscard]] http_response error_response(http_status_code status, response_options extra = {}) const;
    [[nodiscard]] http_response error_response(http_error_view info, response_options extra = {}) const;

    // Formats `info` through the active scoped/global on_error handler (or
    // default problem+json fallback) and returns the resulting response without
    // storing it on the context, for buffered handlers returning http_response.
    [[nodiscard]] task<http_response> invoke_error(http_status_code status, response_options extra = {}) &;
    [[nodiscard]] task<http_response> invoke_error(http_error_view info, response_options extra = {}) &;

    // Formats `info` through the active scoped/global on_error handler (or
    // default JSON/text fallback) and stores the resulting response on the
    // context, ready for the caller to return / co_return directly.
    [[nodiscard]] task<void> respond_error(http_status_code status, response_options extra = {}) &;
    [[nodiscard]] task<void> respond_error(http_error_view info, response_options extra = {}) &;

    // File helpers honor If-Range only for matching strong ETags. Last-Modified
    // dates are weak and do not authorize a partial response. Conditional
    // requests, HEAD and single or multipart ranges keep their settled status.
    //
    // file() opens the file on the worker's blocking pool, not on the worker.
    // static_file() can serve resident bytes from its index; otherwise it
    // opens the indexed file on the same pool. A file-backed response owns the
    // opened handle. The wait observes the file I/O timeout and request stop
    // token. A wait that cannot complete returns 503 file_read_unavailable;
    // missing pool and timed-out opens are also reported to connection_failure_.
    //
    // Both copy their options before returning and static_file() pins the
    // root's immutable index. A cold task remains bound to the host's request
    // scope, but never uses the caller's options or static_root_snapshot object again.
    // An empty static_root_snapshot throws std::logic_error and invalid response_options
    // throw std::invalid_argument at the call. Path, lookup, representation,
    // precondition and file-open failures return the corresponding error
    // response through on_error (or the default renderer).
    //
    // file() opens the file once and the response owns that handle; plain-TCP
    // transfers send from it without resolving the path again. The handle is
    // checked again right before sending: a file changed in place since file()
    // fails a single plain-TCP body before its head leaves and aborts any
    // other transfer before its bytes.
    //
    // head.status_ applies to the full file response (200 when absent).
    // Conditional and range responses keep their settled status. File
    // metadata in head does not apply to an error response.
    [[nodiscard]] task<http_response> file(file_response_options options, response_options head = {}) &;

    // relative_path_ is a decoded file path below the root, such as
    // request().param("*") of a wildcard route; it is never percent-decoded again.
    // '/' and '\\' separate segments. An invalid path (e.g. a dot segment,
    // interior empty segment, absolute path or embedded NUL), or a request
    // for the root without a directory index, returns 403. An unindexed name
    // returns 404; a file no longer matching the index returns 500.
    [[nodiscard]] task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) &;
    // The public overload requires an lvalue even though the task pins the index.
    task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) = delete;

private:
    friend host_type;

    request_exchange() = default;

    // The host's context: context itself, or the one a request_stream wraps.
    [[nodiscard]] context& exchange() noexcept;
    [[nodiscard]] const context& exchange() const noexcept;

    [[nodiscard]] static http_response json_serialized(std::string&& body, const response_options& options);
};

}  // namespace ruvia
