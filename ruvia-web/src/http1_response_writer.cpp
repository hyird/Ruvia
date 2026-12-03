#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio.hpp>
#include <asio/buffer.hpp>
#include <asio/write.hpp>

#include "asio_bridge.h"
#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "context.h"
#include "event_loop.h"
#include "http1_chunked_body.h"
#include "http1_connection_plan.h"
#include "http1_server_response.h"
#include "http1_session_internal.h"
#include "http1_session_state.h"
#include "http_content_negotiation.h"
#include "http_cors.h"
#include "http_exchange_dispatch.h"
#include "http_header.h"
#include "http_io_buffer.h"
#include "http_request.h"
#include "http_response.h"
#include "http_response_stream.h"
#include "io_operation.h"
#include "ip_address.h"
#include "response_file.h"
#include "response_stream_state.h"
#include "route_stream_dispatch.h"
#include "route_table.h"
#include "server_options.h"
#include "server_socket_stream.h"
#include "stop_token.h"
#include "streaming.h"
#include "task.h"
#include "worker_ref.h"

namespace ruvia::detail {
namespace {

// Deferred access-log entries retained across coalesced writes.
constexpr std::size_t retained_deferred_access_entries = 64;

// Only for a final buffered response followed immediately by send shutdown.
// Linux can carry the response tail and FIN together; other platforms keep
// their ordinary send flags. Reusable and streaming writes must not use it.
#if defined(__linux__)
constexpr asio::socket_base::message_flags final_plain_tcp_send_flags = MSG_MORE;
#else
constexpr asio::socket_base::message_flags final_plain_tcp_send_flags = 0;
#endif

// Asio's TLS write_some copies a gather sequence into this much stack
// scratch before SSL_write, so a larger gathered frame leaves as two or
// more records; a single buffer is passed through without that copy.
constexpr std::size_t tls_gather_scratch_bytes = asio::detail::buffer_sequence_adapter<asio::const_buffer, std::array<asio::const_buffer, 3>>::linearisation_storage_size;
// A frame larger than the scratch never takes coalesce_tls_frame()'s
// head_ branch, which resets head_ and so cannot take head_ as input.
static_assert(response_head_retained_heap_bytes < tls_gather_scratch_bytes);

#if defined(_WIN32)
// On Windows plain TCP a single file range longer than this leaves through an
// overlapped TransmitFile from the response's own handle. Shorter ranges,
// multipart bodies, TLS and every other platform read through
// response_file_source, which sends the head and first chunk together.
constexpr std::uint64_t transmit_file_min_bytes = std::uint64_t{16} * 1024;

struct http_response_file_write_result final {
    std::error_code error_;
    // Whether every byte of the head reached the socket before error_.
    bool head_written_{false};
};

// Sends `head`, then the range of `file` from `input`, a handle the caller
// already validated against the file's snapshot. The first TransmitFile
// carries the head. Each later slice starts only while `input` still matches
// the snapshot, and the final byte waits for that check, so a file that
// changes while it is sent never completes its framed length. Touches
// `progress` after every transfer.
task<http_response_file_write_result> write_http_response_file(asio::ip::tcp::socket& socket, std::string_view head, native_file_type input, http_response_file_view file, connection_scanner::entry& progress) {
    http_response_file_write_result result;
    // A null OVERLAPPED would make every TransmitFile call synchronous until
    // the peer drained the whole range, blocking this worker's event loop
    // behind one slow reader; the overlapped call completes through the
    // socket's IOCP instead and carries its file offset explicitly. Progress
    // is only observable when a call completes, so each call sends at most
    // one read-ahead slice, the same granularity at which the pooled reader
    // renews write_timeout and starts each write_completion_timeout. The head
    // rides in the first call's TRANSMIT_FILE_BUFFERS, saving a send and its
    // completion.
    constexpr std::uint64_t max_transmit_file_bytes = response_file_read_ahead_bytes;
    std::uint64_t offset = file.offset();
    std::uint64_t remaining = file.length();
    while (remaining > 0 || !head.empty()) {
        // A zero byte count would mean "the whole file": a call that only
        // finishes the head passes no file at all. The final byte is sent
        // alone, after the handle was checked once more.
        auto next_send = std::min(remaining, max_transmit_file_bytes);
        if (next_send == remaining && remaining > 1) {
            next_send = remaining - 1;
        }
        TRANSMIT_FILE_BUFFERS buffers{};
        buffers.Head = const_cast<char*>(head.data());
        buffers.HeadLength = static_cast<DWORD>(head.size());
        const auto transmit_completion = co_await ruvia::async_asio<std::size_t>([&socket, &buffers, input, offset, next_send = static_cast<DWORD>(next_send)](auto handler) {
            asio::windows::overlapped_ptr operation(socket.get_executor(), std::move(handler));
            operation.get()->Offset = static_cast<DWORD>(offset & UINT64_C(0xffffffff));
            operation.get()->OffsetHigh = static_cast<DWORD>(offset >> 32);
            const auto transmitted = ::TransmitFile(socket.native_handle(), next_send == 0 ? nullptr : input, next_send, 0, operation.get(), buffers.HeadLength == 0 ? nullptr : &buffers, 0);
            const int socket_error = transmitted != FALSE ? 0 : ::WSAGetLastError();
            if (transmitted != FALSE || socket_error == WSA_IO_PENDING) {
                static_cast<void>(operation.release());
                return;
            }
            operation.complete(std::error_code(socket_error, std::system_category()), 0);
        });
        // A failed completion still reports the prefix it transferred, which
        // may cover the head: the response is committed once the head left.
        const auto sent = static_cast<std::uint64_t>(transmit_completion.value());
        if (auto* lifecycle = progress.lifecycle()) {
            lifecycle->note_write(transmit_completion.value());
            lifecycle->note_error(transmit_completion.code());
        }
        const auto head_sent = std::min<std::uint64_t>(sent, head.size());
        const auto file_sent = sent - head_sent;
        head.remove_prefix(static_cast<std::size_t>(head_sent));
        const auto transmit_error = transmit_completion.code();
        if (transmit_error || sent == 0 || file_sent > remaining) {
            result.error_ = transmit_error ? transmit_error : std::error_code(asio::error::operation_aborted);
            result.head_written_ = head.empty();
            co_return result;
        }
        offset += file_sent;
        remaining -= file_sent;
        progress.begin_next_write();
        if (remaining != 0) {
            if (const auto changed = validate_native_file(input, file)) {
                result.error_ = changed;
                result.head_written_ = head.empty();
                co_return result;
            }
        }
    }
    result.head_written_ = true;
    co_return result;
}
#endif

}  // namespace

http1_deferred_access_log::http1_deferred_access_log() noexcept = default;

void http1_deferred_access_log::defer(std::size_t head_end, const http_request& request, ip_address client_address, std::chrono::steady_clock::time_point start, http_status_code status, const request_io_metrics& io_metrics) {
    const auto method = request.method();
    const auto path = request.path();
    const auto text_begin = text_.size();
    const auto required_text = text_begin + method.size() + path.size();
    if (required_text > text_.capacity()) {
        text_.reserve(std::max<std::size_t>(required_text, std::max<std::size_t>(256, text_.capacity() * 2)));
    }
    text_.append(method);
    text_.append(path);
    if (entries_.size() == entries_.capacity()) {
        entries_.reserve(std::max<std::size_t>(8, entries_.capacity() * 2));
    }
    entries_.push_back({
        .head_end_ = head_end,
        .text_begin_ = text_begin,
        .method_bytes_ = method.size(),
        .path_bytes_ = path.size(),
        .client_address_ = client_address,
        .start_ = start,
        .io_metrics_ = io_metrics,
        .known_method_ = request.known_method(),
        .protocol_version_ = request.protocol_version(),
        .status_ = status,
    });
}

void http1_deferred_access_log::complete(const access_log_sink& access_log, ip_address remote_address, std::size_t written) noexcept {
    const std::string_view text = text_;
    for (const auto& entry : entries_) {
        if (entry.head_end_ > written) {
            break;
        }
        const auto fields = text.substr(entry.text_begin_);
        access_log.invoke(access_log_record_access::make({
            .method_ = fields.substr(0, entry.method_bytes_),
            .known_method_ = entry.known_method_,
            .path_ = fields.substr(entry.method_bytes_, entry.path_bytes_),
            .protocol_version_ = entry.protocol_version_,
            .remote_address_ = remote_address,
            .client_address_ = entry.client_address_,
            .status_ = entry.status_,
            .duration_micros_ = access_log_record_access::duration_since(entry.start_),
            .db_count_ = entry.io_metrics_.db_count_,
            .db_duration_micros_ = entry.io_metrics_.db_duration_micros_,
            .redis_count_ = entry.io_metrics_.redis_count_,
            .redis_duration_micros_ = entry.io_metrics_.redis_duration_micros_,
        }));
    }
    reset();
}

void http1_deferred_access_log::reset() noexcept {
    entries_.clear();
    if (entries_.capacity() > retained_deferred_access_entries) {
        std::vector<entry_type>(entries_.get_allocator()).swap(entries_);
    }
    http_clear_string_retaining_small(text_);
}

http1_response_write_start start_response_write(http_response_head_buffer& output, const http_response& response, const http1_response_head_plan& response_plan, std::size_t hold_limit, bool coalesce_for_tls) {
    append_http1_response_head(response, output, response_plan);
    http1_response_write_start start;
    start.head_bytes_ = output.view().size();
    if (response.file_body() || response.has_multipart_file_body()) {
        return start;
    }

    auto body = response_plan.send_body() ? response.body() : std::string_view{};
    if (!body.empty()) {
        const bool can_hold = start.head_bytes_ < hold_limit && body.size() < hold_limit - start.head_bytes_;
        if (can_hold || (coalesce_for_tls && output.can_append_on_stack(body.size()))) {
            output.append(body);
            body = {};
        } else if (coalesce_for_tls && start.head_bytes_ <= server_tls_max_record_plaintext_bytes && body.size() <= server_tls_max_record_plaintext_bytes - start.head_bytes_ && try_coalesce_tls_frame(output, {body})) {
            body = {};
        }
    }
    start.body_ = body;
    start.held_ = body.empty() && output.view().size() < hold_limit;
    return start;
}

std::exception_ptr try_start_buffered_response_write(http_response_head_buffer& response_head, const http_response& response, const http1_response_head_plan& planned_response, bool next_request_buffered, std::optional<http1_response_write_start>& started_write, bool coalesce_for_tls) {
    const auto held_output_bytes = response_head.view().size();
    try {
        started_write.emplace(start_response_write(response_head, response, planned_response, next_request_buffered ? pipelined_output_batch_bytes : 0, coalesce_for_tls));
        return nullptr;
    } catch (...) {
        if (response_head.view().size() != held_output_bytes) {
            // Never flush an orphan head or append an error response as
            // its body. Propagate the real failure and abort this connection.
            throw;
        }
        return std::current_exception();
    }
}

template <typename stream_type>
http1_file_response_body<stream_type>::http1_file_response_body(const http_response& response, const response_file_io& file_io) :
    source_(response, file_io)
#if defined(_WIN32)
    ,
    transmit_file_(transmit_candidate(response))
#endif
{
}

template <typename stream_type>
task<bool> http1_file_response_body<stream_type>::start(const http1_response_head_plan& response_plan) {
    // HEAD and status-suppressed bodies transfer no representation.
    if (response_plan.body_plan().body_suppressed()) {
        co_return true;
    }
#if defined(_WIN32)
    if (transmit_file_) {
        // The framing handle stays valid across an in-place rewrite, which
        // must fail before any byte is sent.
        if (const auto error = validate_native_file(borrowed_native_file(*transmit_file_->opened_file()), *transmit_file_)) {
            transmit_failure_.emplace(response_file_failure::read_failed(error));
            co_return false;
        }
        transmit_ = true;
        co_return true;
    }
#endif
    first_ = co_await source_.next();
    co_return first_.kind() != response_body_chunk::kind_type::failed;
}

template <typename stream_type>
task<http1_buffered_response_write_result> http1_file_response_body<stream_type>::finish(stream_type& stream, http_response_head_buffer& head, const http1_response_head_plan& response_plan, const http1_response_write_start& start, connection_scanner::entry& progress) {
    const auto response_head_bytes = start.head_bytes_;
#if defined(_WIN32)
    if constexpr (std::is_same_v<std::remove_cvref_t<stream_type>, inbound_socket_stream>) {
        if (transmit_) {
            const auto written = co_await write_http_response_file(stream.lowest_layer(), head.view(), borrowed_native_file(*transmit_file_->opened_file()), *transmit_file_, progress);
            co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, written.error_, written.head_written_ ? response_head_bytes : 0);
        }
    }
#endif
    const auto first_written = co_await connection_gather_write(stream, std::array<asio::const_buffer, 2>{asio::buffer(head.view()), asio::buffer(first_.bytes())});
    if (first_written.error_ || !response_plan.send_body()) {
        co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, first_written.error_, first_written.bytes_);
    }
    if (first_.kind() == response_body_chunk::kind_type::end) {
        co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, {}, response_head_bytes);
    }
    for (;;) {
        const auto chunk = co_await source_.next();
        if (chunk.kind() == response_body_chunk::kind_type::end) {
            co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, {}, response_head_bytes);
        }
        if (chunk.kind() == response_body_chunk::kind_type::failed) {
            co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, std::make_error_code(std::errc::io_error), response_head_bytes);
        }
        progress.begin_next_write();
        if (const auto written = co_await connection_gather_write(stream, std::array<asio::const_buffer, 1>{asio::buffer(chunk.bytes())}); written.error_) {
            co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, written.error_, response_head_bytes);
        }
    }
}

template <typename stream_type>
const response_file_failure* http1_file_response_body<stream_type>::failure() const noexcept {
    if (const auto* failure = source_.failure()) {
        return failure;
    }
#if defined(_WIN32)
    if (transmit_failure_) {
        return &*transmit_failure_;
    }
#endif
    return nullptr;
}

#if defined(_WIN32)
template <typename stream_type>
std::optional<http_response_file_view> http1_file_response_body<stream_type>::transmit_candidate([[maybe_unused]] const http_response& response) noexcept {
    if constexpr (std::is_same_v<std::remove_cvref_t<stream_type>, inbound_socket_stream>) {
        if (!response.has_multipart_file_body()) {
            const auto file = response.file_body();
            if (file && file->length() > transmit_file_min_bytes && file->opened_file() != nullptr) {
                return file;
            }
        }
    }
    return std::nullopt;
}
#endif

template <typename stream_type>
bool http1_response_output<stream_type>::start(std::string_view body, bool finish_connection) noexcept {
    body_ = body;
    written_ = {};
    if constexpr (std::is_same_v<std::remove_cvref_t<stream_type>, inbound_socket_stream>) {
        const auto flags = finish_connection ? final_plain_tcp_send_flags : 0;
        const auto output = output_->view();
        const bool completed = body.empty() ? try_plain_tcp_sync_write(*stream_, asio::buffer(output), output.size(), flags, written_.error_, written_.bytes_) : try_plain_tcp_sync_write(*stream_, std::array<asio::const_buffer, 2>{asio::buffer(output), asio::buffer(body)}, output.size() + body.size(), flags, written_.error_, written_.bytes_);
        if (completed && !written_.error_ && finish_connection) {
            shutdown_http_connection_send(stream_->lowest_layer());
        }
        return completed;
    } else {
        return false;
    }
}

template <typename stream_type>
connection_write_outcome http1_response_output<stream_type>::complete() noexcept {
    deferred_access_->complete(*access_log_, remote_address_, written_.bytes_);
    output_->reset();
    body_ = {};
    return written_;
}

template <typename stream_type>
task<std::error_code> http1_response_output<stream_type>::flush() {
    if (empty()) {
        co_return std::error_code{};
    }
    if (!start()) {
        const connection_scanner::entry::phase_scope caller_phase(*progress_);
        const auto completion = co_await async_write_remaining();
        finish(completion.code(), completion.value());
    }
    co_return complete().error_;
}

template <typename stream_type>
http1_interim_response_sink<stream_type>::http1_interim_response_sink(stream_type& stream, const http_request& request, http1_response_output<stream_type>& pending, connection_scanner::entry& scanner_entry) :
    stream_(stream),
    request_(request),
    pending_(pending),
    scanner_entry_(scanner_entry),
    output_(this, write) {}

template <typename stream_type>
task<void> http1_interim_response_sink<stream_type>::write(void* raw, const http_interim_response_head& response) {
    auto& self = *static_cast<http1_interim_response_sink*>(raw);
    // A typical interim head fits the head buffer's inline storage; a
    // larger one is encoded again into heap storage of exactly its size.
    http_response_head_buffer head;
    auto encoded = prepare_http1_interim_response_head(response, std::span<char>(head.stack_cursor(response_head_stack_bytes), response_head_stack_bytes));
    if (const auto* too_small = std::get_if<http1_interim_response_buffer_too_small>(&encoded)) {
        const auto head_bytes = too_small->required_head_bytes();
        head.append_generated(head_bytes, [&](char* out) noexcept {
            encoded = prepare_http1_interim_response_head(response, std::span<char>(out, head_bytes));
        });
    }
    // Validation threw http1_response_head_error before any buffer was
    // touched; an exactly sized buffer always holds the prepared head.
    const auto* prepared = &std::get<prepared_http1_interim_response>(encoded);
    if (prepared->connection_disposition() != http1_interim_connection_disposition::unchanged) {
        throw std::invalid_argument("application interim response cannot close the exchange");
    }
    if (self.request_.protocol_version() == http_protocol_version::http10) {
        // RFC 9110 §15.2: a server MUST NOT send a 1xx response to an
        // HTTP/1.0 client, which would take it as the final response.
        // Interim heads are advisory, so the exchange simply omits it.
        co_return;
    }
    if (!self.pending_.empty()) {
        if (const auto error = co_await self.pending_.flush()) {
            throw inbound_transport_error(error, "failed to write HTTP/1 responses before an interim response");
        }
    }
    const connection_scanner::entry::write_scope write_stall_clock(self.scanner_entry_);
    const auto completion = co_await async_asio<std::size_t>([&self, bytes = prepared->head()](auto handler) {
        asio::async_write(self.stream_, asio::buffer(bytes), std::move(handler));
    });
    if (completion.code()) {
        throw inbound_transport_error(completion.code(), "failed to write HTTP/1 interim response");
    }
}

template <typename stream_type>
response_stream_sink<stream_type>::response_stream_sink(stream_type& stream, worker_codecs& codecs, http_response_head_buffer& head, connection_scanner::entry& scanner_entry, const worker_ref& worker_value, const http_cors_policy* cors, http1_response_stream_plan plan, http1_response_stream_plan consumed_plan, lazy_buffered_body<stream_type>& request_body, http_response_coding_selection response_coding, const compression_config* compression, stop_source& request_stop, bool request_pipelined) noexcept :
    stream_(stream),
    head_(head),
    trailers_(),
    scanner_entry_(scanner_entry),
    worker_(worker_value),
    cors_(cors),
    plan_(plan),
    consumed_plan_(consumed_plan),
    request_body_(request_body),
    connection_plan_(plan.request_connection_plan().require_close()),
    compression_(codecs, response_coding, compression),
    request_stop_(request_stop),
    request_pipelined_(request_pipelined) {
    request_body_.reader().observe_completion(this, &arm_peer_monitor_on_body_completion);
}

template <typename stream_type>
void response_stream_sink<stream_type>::arm_peer_monitor() {
    if (peer_monitor_ || peer_monitor_retired_ || state_.ended() || state_.aborted() || request_body_.consumption() != http1_request_body_consumption::complete) {
        return;
    }
    peer_monitor_.emplace(stream_, worker_, request_stop_, request_pipelined_, request_body_.pipeline_size());
    try {
        peer_monitor_->start();
    } catch (...) {
        peer_monitor_.reset();
        throw;
    }
}

template <typename stream_type>
void response_stream_sink<stream_type>::retire_peer_monitor() noexcept {
    peer_monitor_retired_ = true;
    request_body_.reader().observe_completion(nullptr, nullptr);
    if (peer_monitor_) {
        peer_monitor_->cancel();
    }
}

template <typename stream_type>
task<void> response_stream_sink<stream_type>::join_peer_monitor() {
    return peer_monitor_->join();
}

template <typename stream_type>
task<stream_commit_result> response_stream_sink<stream_type>::commit() {
    if (state_.committed()) {
        throw std::logic_error("response stream is already committed");
    }
    co_await commit_head(http_response_trailer_intent::none);
    co_return state_.ended() ? stream_commit_result::completed : stream_commit_result::body;
}

template <typename stream_type>
void response_stream_sink<stream_type>::ensure_peer_writable() const {
    if (peer_monitor_) {
        peer_monitor_->ensure_writable();
    }
}

template <typename stream_type>
void response_stream_sink<stream_type>::mark_write_failure(const std::error_code& error) noexcept {
    request_stop_.request_stop();
    if (peer_monitor_) {
        peer_monitor_->write_failed(error);
    }
    state_.mark_aborted();
}

template <typename stream_type>
void response_stream_sink<stream_type>::fail_write(const std::error_code& error, const char* what) {
    mark_write_failure(error);
    throw inbound_transport_error(error, what);
}

template <typename stream_type>
void response_stream_sink<stream_type>::bind_context(context* context_value) {
    state_.bind_context(context_value);
}

template <typename stream_type>
void response_stream_sink<stream_type>::release_context() noexcept {
    state_.release_context();
}

template <typename stream_type>
template <std::size_t buffer_count>
auto response_stream_sink<stream_type>::write_to_stream(std::array<asio::const_buffer, buffer_count> buffers) {
    ensure_peer_writable();
    return connection_gather_write(stream_, buffers);
}

template <typename stream_type>
void response_stream_sink<stream_type>::coalesce_tls_frame(std::array<asio::const_buffer, 3>& buffers, std::string_view first, std::string_view second, std::string_view third) noexcept {
    if constexpr (!std::is_same_v<std::remove_cvref_t<stream_type>, inbound_socket_stream>) {
        const auto total_bytes = first.size() + second.size() + third.size();
        if (total_bytes <= response_head_retained_heap_bytes) {
            head_.reset();
            if (try_coalesce_tls_frame(head_, {first, second, third})) {
                buffers = {asio::buffer(head_.view()), asio::const_buffer{}, asio::const_buffer{}};
            }
            return;
        }
        if (second.size() > server_tls_max_record_plaintext_bytes) {
            return;
        }
        tls_frame_.clear();
        try {
            tls_frame_.reserve(total_bytes);
        } catch (const std::bad_alloc&) {
            return;
        }
        tls_frame_.append(first);
        tls_frame_.append(second);
        tls_frame_.append(third);
        buffers = {asio::buffer(tls_frame_), asio::const_buffer{}, asio::const_buffer{}};
    }
}

template <typename stream_type>
void response_stream_sink<stream_type>::arm_peer_monitor_on_body_completion(void* target) {
    static_cast<response_stream_sink*>(target)->arm_peer_monitor();
}

template <typename stream_type>
task<void> response_stream_sink<stream_type>::commit_head(http_response_trailer_intent trailer_intent) {
    ensure_peer_writable();
    if (state_.committed()) {
        if (trailer_intent == http_response_trailer_intent::present) {
            state_.ensure_trailers_allowed();
        }
        co_return;
    }

    co_await commit_streaming_response_head(
        state_, compression_, cors_,
        [this] {
        ensure_peer_writable();
    },
        [this, trailer_intent](http_response&& response) {
        // The request body is settled at commit: read in full by now, the
        // connection stays reusable; anything less closes it after the
        // stream, since the body bytes still in the socket would be read as
        // the next request.
        if (request_body_.consumption() == http1_request_body_consumption::complete) {
            plan_ = consumed_plan_;
        }
        auto stream_head = prepare_http1_response_stream_head(std::move(response), plan_, trailer_intent);
        compression_.activate(stream_head.commit_plan().body_plan());

        head_.reset();
        append_http1_response_head(stream_head.response(), head_, stream_head.response_head_plan());
        connection_plan_ = stream_head.connection_plan();
        framing_ = stream_head.response_head_plan().framing().kind();
        remaining_content_length_ = stream_head.response_head_plan().framing().content_length();
        return stream_head.commit_plan();
    });
    arm_peer_monitor();
    // As in Pingora, a head declaring a non-empty Content-Length is not
    // sent alone: it stays in head_ and leaves with the first body bytes
    // in that write, which completes only once both reached the transport.
    // Every other head is sent now: unknown-length content may be produced
    // in real time, and a bodyless or empty message has already ended.
    if (framing_ == http1_framing_kind::known_length && remaining_content_length_ != 0) {
        co_return;
    }
    std::error_code ec;
    {
        const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
        const auto write_result = co_await write_to_stream(std::array<asio::const_buffer, 1>{asio::buffer(head_.view())});
        ec = write_result.error_;
    }
    if (ec) {
        fail_write(ec, "failed to write HTTP response stream head");
    }
}

template <typename stream_type>
task<sleep_status> response_stream_sink<stream_type>::sleep(timeout_duration duration, const stop_token& stop_token_value) {
    state_.ensure_body_allowed();
    co_return co_await sleep_for(worker_, duration, stop_token_value);
}

template <typename stream_type>
task<void> response_stream_sink<stream_type>::write(std::string_view chunk) {
    ensure_peer_writable();
    state_.ensure_body_allowed();
    if (chunk.empty() || !compression_.active()) {
        return write_encoded(chunk);
    }
    return compression_.write(chunk, state_, [this](std::string_view encoded) {
        return write_encoded(encoded);
    });
}

template <typename stream_type>
task<void> response_stream_sink<stream_type>::write_encoded(std::string_view chunk) {
    if (chunk.empty()) {
        co_return;
    }

    // Raw body bytes need no framing; Asio's buffer preparation drops the
    // empty trailing views, so neither the socket gather nor TLS
    // linearisation copies a lone chunk.
    std::array<asio::const_buffer, 3> buffers{asio::buffer(chunk)};
    std::optional<http1_chunk_header> chunk_header;
    bool head_held = false;
    if (framing_ == http1_framing_kind::known_length) {
        // The declared Content-Length delimits the message: raw bytes, and
        // no byte past it (RFC 9112 §6.3). An overrun leaves the head's
        // promise unkeepable, so the connection closes after the stream.
        if (chunk.size() > remaining_content_length_) {
            state_.mark_aborted();
            throw std::length_error("HTTP/1 response exceeds Content-Length");
        }
        // commit_head() held the head back for these first body bytes.
        head_held = !head_.view().empty();
        if (head_held) {
            buffers = {asio::buffer(head_.view()), asio::buffer(chunk), asio::const_buffer{}};
            // A first frame that fits one TLS record but not Asio's
            // gather scratch leaves as one record from tls_frame_; a
            // smaller one already does from the scratch, and a larger
            // one keeps the gather. Later body bytes are a lone buffer.
            const auto first_frame_bytes = head_.view().size() + chunk.size();
            if (first_frame_bytes > tls_gather_scratch_bytes && first_frame_bytes <= server_tls_max_record_plaintext_bytes) {
                coalesce_tls_frame(buffers, head_.view(), chunk, {});
            }
        }
        remaining_content_length_ -= chunk.size();
    } else if (framing_ == http1_framing_kind::chunked) {
        chunk_header.emplace(chunk.size());
        buffers = {asio::buffer(chunk_header->view()), asio::buffer(chunk), asio::buffer(http1_chunk_data_terminator)};
        coalesce_tls_frame(buffers, chunk_header->view(), chunk, http1_chunk_data_terminator);
    }
    // A close-delimited body is written raw; the connection close (forced
    // once the stream ends) is what delimits the message.
    std::error_code ec;
    {
        const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
        const auto write_result = co_await write_to_stream(buffers);
        ec = write_result.error_;
    }
    if (ec) {
        fail_write(ec, "failed to write HTTP response stream body");
    }
    if (head_held) {
        head_.reset();
    }
}

template <typename stream_type>
task<void> response_stream_sink<stream_type>::end(std::span<const http_header_view> trailers) {
    if (state_.ended()) {
        if (!trailers.empty()) {
            throw std::logic_error("response stream is already ended");
        }
        co_return;
    }
    ensure_peer_writable();

    const auto trailer_section = validate_http_response_trailers(trailers);
    const auto trailer_intent = response_trailer_intent(trailer_section);
    http_clear_string_retaining_small(trailers_);
    if (!trailer_section.empty()) {
        append_http1_response_trailers(trailers_, trailer_section);
    }

    co_await commit_head(trailer_intent);
    ensure_peer_writable();
    if (state_.ended()) {
        co_return;
    }
    if (compression_.active()) {
        co_await finish_streaming_response_compression(compression_, state_, [this](std::string_view encoded) {
            return write_encoded(encoded);
        });
    }
    ensure_peer_writable();
    if (framing_ == http1_framing_kind::known_length) {
        // A stream that ends short of its Content-Length is an incomplete
        // message: the connection closes so the client sees it (RFC 9112 §8).
        if (remaining_content_length_ != 0) {
            state_.mark_aborted();
            throw std::invalid_argument("HTTP/1 response ended before its declared Content-Length");
        }
        state_.mark_ended();
        co_return;
    }
    if (framing_ == http1_framing_kind::close_delimited) {
        // No last-chunk terminator: the connection close delimits the body.
        state_.mark_ended();
        co_return;
    }

    // The protocol primitive owns the last-chunk and trailer-section delimiters;
    // this runtime layer only submits their byte views to the socket.
    std::array<asio::const_buffer, 3> buffers{asio::buffer(http1_last_chunk_prefix), asio::buffer(trailers_), asio::buffer(http1_trailer_section_terminator)};
    coalesce_tls_frame(buffers, http1_last_chunk_prefix, trailers_, http1_trailer_section_terminator);
    std::error_code ec;
    {
        const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
        const auto write_result = co_await write_to_stream(buffers);
        ec = write_result.error_;
    }
    if (ec) {
        fail_write(ec, "failed to write HTTP response stream end");
    }
    state_.mark_ended();
}

template <typename stream_type>
task<http1_session_request_completion> dispatch_http_response_stream_route(http1_route_dispatch<stream_type> d, http_response_head_buffer& response_head, std::size_t head_bytes, const resolved_route& resolved, std::string_view request_bytes, protocol_byte_limit body_limit_value, std::string& pipeline_stash) {
    const auto body_and_pipeline = http_body_and_pipeline(head_bytes, request_bytes);
    http_lazy_buffered_body_route_state<stream_type> body_state;
    const auto body_setup_failure = try_prepare_http_lazy_buffered_body_route(body_state, d, body_limit_value, body_and_pipeline);
    if (body_setup_failure != nullptr) {
        co_return co_await complete_failed_http_route(d.scanner_entry_, body_setup_failure, d.parsed_, d.routes_, d.base_route_services_, d.response_);
    }
    const auto close_policy = d.request_sequence_.next_response_close_policy();
    // A body that arrived in full with the head does not cost the stream its
    // reuse even if the handler never reads it: completion consumes it
    // without I/O.
    const auto unread_body_consumption = buffered_request_body_bytes(d.parsed_.body_plan(), body_and_pipeline, body_limit_value) ? http1_request_body_consumption::complete : http1_request_body_consumption::incomplete;
    const auto stream_plan = plan_http1_response_stream(d.parsed_, close_policy, unread_body_consumption);
    using response_sink_type = response_stream_sink<stream_type>;
    const auto& route = resolved.route();
    const auto& endpoint = *route.endpoint().response_stream();
    body_reader stream_body_facade = make_body_reader_facade(body_state.body_->loader().reader());
    if (endpoint.request_body_mode() == request_body_mode::stream) {
        d.base_route_services_.bind_streaming_request_body(stream_body_facade);
        d.base_route_services_.bind_request_trailers(body_state.body().trailers());
    } else {
        d.base_route_services_ = body_state.with_loader(d.base_route_services_);
    }
    // The client closing the connection while the handler waits, or a failed
    // write, stops the request: context::stop_token() combines it with the
    // worker's stop, so every framework wait of the handler observes it.
    stop_source peer_stop;
    const stop_group request_stop{d.base_route_services_.get_stop_token(), peer_stop.token()};
    const auto request_stop_token = request_stop.token();
    d.base_route_services_.bind_stop_token(request_stop_token);
    response_sink_type response_sink(d.stream_, *d.options_.codecs_, response_head, d.scanner_entry_, d.base_route_services_.worker(), d.cors_, stream_plan, plan_http1_response_stream(d.parsed_, close_policy, http1_request_body_consumption::complete), body_state.body(), d.response_coding_, d.options_.compression_ ? &*d.options_.compression_ : nullptr, peer_stop, d.request_pipelined_);

    // The handler stays in the session's idle deadman phase; the sink times
    // its own writes.
    std::optional<response_stream_dispatch_result> dispatched;
    std::exception_ptr escaped_failure;
    try {
        // This request arrived before the peer ended its request direction:
        // that end is no abandonment of it, and the transport has no input left.
        if (d.request_sequence_.request_input_ended()) {
            response_sink.retire_peer_monitor();
        }
        response_sink.arm_peer_monitor();
        dispatched.emplace(co_await dispatch_response_stream_with(response_sink, d.routes_, d.parsed_.request(), resolved, d.base_route_services_, [&response_sink] {
            return response_sink.peer_aborted();
        }));
    } catch (...) {
        escaped_failure = std::current_exception();
    }
    // Even error recovery can throw. Drain the reader before the body, sink,
    // stream, or their borrowed request storage may be destroyed or reused.
    response_sink.retire_peer_monitor();
    if (response_sink.peer_eof_monitoring()) {
        try {
            co_await response_sink.join_peer_monitor();
        } catch (...) {
            const auto monitor_failure = std::current_exception();
            const auto* reported_failure = dispatched ? dispatched->failed_after_commit() : nullptr;
            if (escaped_failure != nullptr || reported_failure != nullptr) {
                const auto prior_failure = escaped_failure != nullptr ? escaped_failure : reported_failure->exception();
                if (monitor_failure != prior_failure) {
                    d.options_.connection_failure_.invoke(d.base_route_services_.remote_address(), monitor_failure);
                }
            } else {
                escaped_failure = monitor_failure;
            }
        }
    }
    if (response_sink.request_input_ended()) {
        d.request_sequence_.mark_request_input_ended();
    }
    if (escaped_failure != nullptr) {
        if (!response_sink.committed()) {
            std::rethrow_exception(escaped_failure);
        }
        dispatched.emplace(response_stream_dispatch_result::make_failed_after_commit(committed_response_stream_status(response_sink), escaped_failure));
    }
    auto& result_value = *dispatched;

    if (const auto* failed = result_value.failed_after_commit()) {
        if (auto* lifecycle = d.base_route_services_.connection_lifecycle_value()) {
            lifecycle->note_exception(failed->exception());
        }
        d.options_.connection_failure_.invoke(d.base_route_services_.remote_address(), failed->exception());
        co_return http1_session_request_completion::make_truncated_stream(response_sink.connection_plan(), failed->status());
    }
    // The cancelled read can deliver a peer end after dispatch already
    // returned. Classify only after joining, when its final result is known.
    if (result_value.aborted_before_commit() != nullptr || result_value.aborted_after_commit() != nullptr || response_sink.peer_aborted()) {
        if (!response_sink.committed()) {
            throw inbound_transport_error(asio::error::eof, "HTTP response stream aborted before commit");
        }
        co_return http1_session_request_completion::make_truncated_stream(response_sink.connection_plan(), committed_response_stream_status(response_sink));
    }

    if (auto* recovered = result_value.recovered_failure()) {
        d.base_route_services_.set_connection_close_reason(connection_close_reason::handler_error);
        d.response_ = std::move(*recovered).take_response();
        d.scanner_entry_.touch();
        co_return close_with_framework_response(d.response_, stream_plan.request_connection_plan());
    }
    auto& body_reader_value = body_state.body().reader();
    body_reader_value.consume_buffered_body();
    if (auto* route_response = result_value.route_response()) {
        d.response_ = std::move(*route_response).take_response();
        d.scanner_entry_.touch();
        co_return complete_successful_http_body_route(d.scanner_entry_, d.response_, d.parsed_.connection_plan(), d.request_sequence_, body_reader_value.consumption(), request_bytes.size(), pipeline_stash, [&body_reader_value, &response_sink](std::string& stash) {
            return body_reader_value.take_pipeline(stash, response_sink.monitored_pipeline());
        });
    }

    // Only the completed committed alternative remains.
    const auto committed_status = result_value.committed_status();

    auto connection_plan = response_sink.connection_plan();
    d.request_sequence_.complete_committed_response(connection_plan);
    // A reusable head promised a body read in full or buffered in full; a
    // read the handler failed after commit breaks that promise, so the
    // connection closes after the stream instead.
    if (body_reader_value.consumption() != http1_request_body_consumption::complete) {
        connection_plan = connection_plan.require_close();
    }
    if (connection_plan.close_policy() != http1_close_policy::allow_reuse) {
        co_return http1_session_request_completion::make_committed_stream(connection_plan, *committed_status, head_bytes);
    }
    // What followed the body is the next request, in the read buffer or in
    // the reader's own over-read.
    const auto pipeline = body_reader_value.take_pipeline(pipeline_stash, response_sink.monitored_pipeline());
    if (!pipeline.stashed_.empty()) {
        co_return http1_session_request_completion::make_committed_stream_pipeline_restore(connection_plan, *committed_status, pipeline.stashed_);
    }
    co_return http1_session_request_completion::make_committed_stream(connection_plan, *committed_status, request_bytes.size() - pipeline.read_buffer_suffix_bytes_);
}

template class http1_file_response_body<inbound_socket_stream>;
template class http1_file_response_body<server_tls_stream>;
template class http1_response_output<inbound_socket_stream>;
template class http1_response_output<server_tls_stream>;
template class http1_interim_response_sink<inbound_socket_stream>;
template class http1_interim_response_sink<server_tls_stream>;
template class response_stream_sink<inbound_socket_stream>;
template class response_stream_sink<server_tls_stream>;
template task<http1_session_request_completion> dispatch_http_response_stream_route<inbound_socket_stream>(http1_route_dispatch<inbound_socket_stream>, http_response_head_buffer&, std::size_t, const resolved_route&, std::string_view, protocol_byte_limit, std::string&);
template task<http1_session_request_completion> dispatch_http_response_stream_route<server_tls_stream>(http1_route_dispatch<server_tls_stream>, http_response_head_buffer&, std::size_t, const resolved_route&, std::string_view, protocol_byte_limit, std::string&);

}  // namespace ruvia::detail
