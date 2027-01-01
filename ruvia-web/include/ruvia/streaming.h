#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

class http_client_request_body_writer;

namespace detail {
class response_stream_channel;
struct streaming_access;

// finish() snapshots its input synchronously, so unlike stored options it
// can also accept a braced list or a temporary array of views.
template <typename range_type>
concept immediate_trailer_list = !std::convertible_to<range_type&&, borrowed_response_headers> && std::constructible_from<argument_list<http_header_view>, range_type&&>;
}  // namespace detail

class body_reader final {
private:
    friend struct detail::streaming_access;
    friend class http_client_request_body_writer;
    friend class multipart_reader;

    using read_type = function_ref<task<std::optional<std::span<const std::byte>>>(operation_options)>;

    body_reader(const worker_ref& worker_value, void* target, read_type::invoke_type read) noexcept :
        read_(read_type::from_raw(target, read)),
        worker_(&worker_value),
        operation_scope_(worker_value) {}

public:
    body_reader(const body_reader&) = delete;
    body_reader& operator=(const body_reader&) = delete;

    /// Reads the next chunk of the streamed request body.
    /// @warning The returned view borrows the connection read buffer and is only valid
    /// until the next read operation starts; copy it out if you need to retain it past then.
    /// An empty optional signals end-of-body. Only one read operation may run at a time;
    /// starting another before it completes throws because concurrent consumers cannot
    /// safely share the borrowed buffer. Unstarted operations may coexist.
    /// HTTP/1 enters the interim-write operation only while a 100 Continue is
    /// pending; later reads do not repeat that operation.
    /// `operation` 的超时或停止只结束本次等待，抛 system_error（timed_out /
    /// operation_canceled），不返回 EOF；已缓冲正文保留，可继续读取。
    /// 不取消响应方向，不放宽服务器已有正文超时；非正超时抛 invalid_argument。
    /// 启动的任务仍须等待完成后再释放宿主。
    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) &;

    /// Reads the next chunk as characters without charset conversion or UTF-8
    /// validation. Chunk boundaries may split encoded characters. Shares read()'s
    /// lifetime, linear operation and `operation` contract.
    [[nodiscard]] task<std::optional<std::string_view>> read_text(operation_options operation = {}) &;

    // Relays the same bytes as read(), without copying into the upload queue.
    // Both lanes are reserved for the entire operation. Does not finish the upload.
    [[nodiscard]] task<void> pipe_to(http_client_request_body_writer& output, operation_options operation = {}) &;

private:
    read_type read_;
    bool read_active_{false};
    const worker_ref* worker_{nullptr};
    ::ruvia::capability_scope operation_scope_;
};

namespace detail {

// 仅句柄移动；操作绑定到地址稳定的请求通道，不借用发起操作的句柄。
class response_stream_handle final {
public:
    explicit response_stream_handle(response_stream_channel& channel);
    response_stream_handle(response_stream_handle&& other) noexcept;
    response_stream_handle& operator=(response_stream_handle&&) = delete;
    response_stream_handle(const response_stream_handle&) = delete;
    response_stream_handle& operator=(const response_stream_handle&) = delete;

    [[nodiscard]] response_stream_channel& channel() const;
    [[nodiscard]] bool aborted() const noexcept;
    void consume() noexcept {
        channel_ = nullptr;
    }

private:
    response_stream_channel* channel_;
    capability_registration<&response_stream_handle::consume> registration_;
};

}  // namespace detail

// 只有 commit 成功且协议允许正文时才产生写入器。写入共用一条线性通道；
// 冷任务可以共存，重叠启动抛 logic_error。移后、已消费或请求结束的句柄失效。
class response_stream_writer final {
public:
    /// 调用返回前拥有化正文；借用字节复制，右值缓冲移入，shared_bytes 保活至写完。
    [[nodiscard]] task<void> write(outbound_bytes chunk, operation_options operation = {}) &;
    [[nodiscard]] task<void> writeln(outbound_bytes chunk, operation_options operation = {}) &;

    // 整批占用一次输出通道和一个期限；不拼接正文。保留输入顺序，忽略空段。
    [[nodiscard]] task<void> writev(std::vector<outbound_bytes> chunks, operation_options operation = {}) &;
    // 移入可读窗口，成功后清空并返还原缓冲区（保留容量），无悬空借用。
    [[nodiscard]] task<http_io_buffer> write_reusable(http_io_buffer buffer, operation_options operation = {}) &;
#if defined(__linux__)
    // The caller retains fd through completion. A short result advances the
    // range; zero requires a buffered write from the same offset.
    [[nodiscard]] task<std::size_t> write_file_some(int fd, std::uint64_t offset, std::size_t length, operation_options operation = {}) &;
#endif
    // 等待当前协议允许继续生产正文，返回建议块长，不预占后续写入额度。
    // 声明的 Content-Length 用尽时返回 0，此时只能结束响应。
    [[nodiscard]] task<std::size_t> wait_writable(operation_options operation = {}) &;

    /// 与请求取消令牌联动。duration 是睡眠目标，不是操作时限。
    [[nodiscard]] task<sleep_status> sleep(timeout_duration duration, stop_token stop = {}) &;
    /// 句柄已失效或已观察到实际失败/取消；false 不保证对端仍连接。
    [[nodiscard]] bool aborted() const noexcept;

    /// 返回冷任务前校验预算并拥有化 Trailer，成功返回即消费写入能力。
    /// HTTP/1.0 等分帧无法承载的可选 Trailer 会被省略。
    [[nodiscard]] task<void> finish(borrowed_response_headers trailers = {}, operation_options operation = {}) &&;
    template <detail::immediate_trailer_list range_type = std::initializer_list<http_header_view>>
    [[nodiscard]] task<void> finish(range_type&& trailers, operation_options operation = {}) && {
        return std::move(*this).finish(std::span<const http_header_view>(trailers), std::move(operation));
    }

private:
    friend class detail::response_stream_channel;
    friend struct detail::streaming_access;
    friend class sse_writer;
    explicit response_stream_writer(detail::response_stream_channel& channel);
    detail::response_stream_handle handle_;
};

class sse_writer final {
public:
    [[nodiscard]] task<void> write(const sse_message& message, operation_options operation = {}) &;
    // Writes an SSE comment (": ...\n\n"), commonly used for keep-alive heartbeats.
    [[nodiscard]] task<void> write_comment(borrowed_text comment = {}, operation_options operation = {}) &;
    [[nodiscard]] task<sleep_status> sleep(timeout_duration duration, stop_token stop = {}) &;
    [[nodiscard]] bool aborted() const noexcept;
    [[nodiscard]] task<void> finish(borrowed_response_headers trailers = {}, operation_options operation = {}) &&;
    template <detail::immediate_trailer_list range_type = std::initializer_list<http_header_view>>
    [[nodiscard]] task<void> finish(range_type&& trailers, operation_options operation = {}) && {
        return std::move(*this).finish(std::span<const http_header_view>(trailers), std::move(operation));
    }

private:
    friend class detail::response_stream_channel;
    explicit sse_writer(detail::response_stream_channel& channel);
    response_stream_writer writer_;
};

class response_stream_head final {
public:
    /// 提交响应头和 session。HEAD、304 等正常完成返回 nullopt，不取消请求。
    /// HTTP/1 非空定长头随首次正文写出；其他分帧在 commit 时写出。
    /// 提交前失败仍可替换为缓冲错误响应。输出操作超时或停止中止本请求流，
    /// 抛 system_error；启动前已停止则不发出字节。非正超时抛 invalid_argument。
    [[nodiscard]] task<std::optional<response_stream_writer>> commit(operation_options operation = {}) &&;
    /// 不生产正文，直接提交并结束响应。
    [[nodiscard]] task<void> finish(borrowed_response_headers trailers = {}, operation_options operation = {}) &&;
    template <detail::immediate_trailer_list range_type = std::initializer_list<http_header_view>>
    [[nodiscard]] task<void> finish(range_type&& trailers, operation_options operation = {}) && {
        return std::move(*this).finish(std::span<const http_header_view>(trailers), std::move(operation));
    }

private:
    friend class stream_context_response;
    friend class sse_head;
    explicit response_stream_head(detail::response_stream_channel& channel);
    detail::response_stream_handle handle_;
};

class sse_head final {
public:
    [[nodiscard]] task<std::optional<sse_writer>> commit(operation_options operation = {}) &&;
    [[nodiscard]] task<void> finish(borrowed_response_headers trailers = {}, operation_options operation = {}) &&;
    template <detail::immediate_trailer_list range_type = std::initializer_list<http_header_view>>
    [[nodiscard]] task<void> finish(range_type&& trailers, operation_options operation = {}) && {
        return std::move(*this).finish(std::span<const http_header_view>(trailers), std::move(operation));
    }

private:
    friend class stream_context_response;
    explicit sse_head(detail::response_stream_channel& channel);
    response_stream_head head_;
};

class multipart_reader final {
public:
    multipart_reader(body_reader& body_reader_value, multipart_parse_options options) :
        body_reader_(nullptr),
        state_(std::in_place_type<expired_state_type>),
        operation_scope_(*body_reader_value.worker_) {
        if (body_reader_value.operation_scope_.active()) {
            state_.emplace<multipart_parser>(options);
            body_reader_ = &body_reader_value;
            registration_.bind(body_reader_value.operation_scope_, *this);
        }
    }

    multipart_reader(const multipart_reader&) = delete;
    multipart_reader& operator=(const multipart_reader&) = delete;
    multipart_reader(multipart_reader&&) = delete;
    multipart_reader& operator=(multipart_reader&&) = delete;

    /// Returns one typed chunk of the current multipart part. All returned views
    /// remain valid only until the next read operation starts, parent body-reader
    /// expiry, or this reader's destruction. Unstarted read operations may coexist.
    /// `operation` bounds every body read this call makes, as body_reader::read()
    /// does one: a timeout or stop ends only this call and parsing resumes on the next.
    [[nodiscard]] task<std::optional<multipart_stream_part>> read(operation_options operation = {}) &;

private:
    struct finished_state_type final {};
    struct failed_state_type final {};
    struct expired_state_type final {};

    using state_type = std::variant<multipart_parser, finished_state_type, failed_state_type, expired_state_type>;

    class read_guard_type final {
    public:
        explicit read_guard_type(multipart_reader& reader_value) noexcept :
            reader_(reader_value) {}
        read_guard_type(const read_guard_type&) = delete;
        read_guard_type& operator=(const read_guard_type&) = delete;

        ~read_guard_type() {
            if (!committed_ && std::holds_alternative<multipart_parser>(reader_.state_)) {
                reader_.state_.emplace<failed_state_type>();
            }
        }

        void commit() noexcept {
            committed_ = true;
        }

    private:
        multipart_reader& reader_;
        bool committed_{false};
    };

    [[nodiscard]] body_reader& get_body_reader() const;
    void expire_capability() noexcept;

    body_reader* body_reader_;
    state_type state_;
    bool read_active_{false};
    ::ruvia::capability_scope operation_scope_;
    ::ruvia::capability_registration<&multipart_reader::expire_capability> registration_;

    [[nodiscard]] task<std::optional<multipart_stream_part>> read_task(operation_options operation);
};

}  // namespace ruvia
