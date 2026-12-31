#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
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
#include <asio/cancellation_signal.hpp>
#include <asio/write.hpp>
#if defined(__linux__)
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/sendfile.h>
#endif

#include "context/http_exchange_dispatch.h"
#include "context/http_field_snapshot.h"
#include "context/response_send_tracker.h"
#include "context/response_stream_state.h"
#include "file/response_file.h"
#include "routing/route_stream_dispatch.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_abort.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/http1/http1_session_internal.h"
#include "server/http1/http1_session_state.h"
#include "server/server_options.h"
#include "transport/tcp/server_socket_stream.h"
#include "transport/tls/tls.h"

namespace ruvia::detail {
namespace {

// Fits WSASend and the portable Asio adapter, including framing buffers.
constexpr std::size_t gather_limit = 16;

// Framing decisions have no side effects. In particular, an overrun never
// releases a held head or stages a partial chunk before the sink aborts.
enum class http1_stream_payload { raw,
    head_and_data,
    chunk,
    overrun };

[[nodiscard]] constexpr http1_stream_payload plan_stream_payload(http1_framing_kind framing, std::uint64_t remaining, std::size_t size, bool head_pending) noexcept {
    if (framing == http1_framing_kind::known_length) {
        if (size > remaining) {
            return http1_stream_payload::overrun;
        }
        return head_pending ? http1_stream_payload::head_and_data : http1_stream_payload::raw;
    }
    return framing == http1_framing_kind::chunked ? http1_stream_payload::chunk : http1_stream_payload::raw;
}

// Deferred access-log entries retained across coalesced writes.
constexpr std::size_t retained_deferred_access_entries = 64;

[[nodiscard]] std::string_view prepare_upgrade_continue_head(const http_request_expectations& expectations, http_status_code status, std::span<char, 64> continue_bytes) {
    if (status != http_status::switching_protocols || !expectations.continue_before_switching_protocols()) {
        return {};
    }
    const auto prepared = prepare_http1_interim_response_head(http_interim_response_head(http_status::continue_), continue_bytes);
    const auto* prepared_head = std::get_if<prepared_http1_interim_response>(&prepared);
    if (prepared_head == nullptr) {
        throw std::logic_error("cannot prepare HTTP/1 100 Continue head");
    }
    return prepared_head->head();
}

// Only for a final buffered response followed immediately by send shutdown.
// Linux can carry the response tail and FIN together; other platforms keep
// their ordinary send flags. Reusable and streaming writes must not use it.
#if defined(__linux__)
constexpr asio::socket_base::message_flags final_plain_tcp_send_flags = MSG_MORE;
#else
constexpr asio::socket_base::message_flags final_plain_tcp_send_flags = 0;
#endif

// Leave small gathers to the transport. Coalesce larger first frames that
// still fit a single TLS record. The threshold is a local tuning choice.
constexpr std::size_t tls_gather_coalesce_threshold = 8192;
// The coalescing path cannot use head_ as both source and scratch.
static_assert(response_head_retained_heap_bytes < tls_gather_coalesce_threshold);

[[nodiscard]] auto wait_for_http1_output(asio::ip::tcp::socket& socket, asio::cancellation_slot cancellation = {}) {
    return ruvia::async_asio([&socket, cancellation](auto handler) {
        socket.async_wait(asio::socket_base::wait_write, asio::bind_cancellation_slot(cancellation, std::move(handler)));
    });
}

#if defined(__linux__)
struct native_file_write_result final {
    std::error_code error_{};
    std::size_t bytes_{};
    bool file_error_{};
};

// sendfile has no MSG_NOSIGNAL. Preserve any pending SIGPIPE and drain a new
// one even on a positive short write, before restoring this pool thread's mask.
[[nodiscard]] native_file_write_result send_file_some(int output, const response_file_source::native_range& range) noexcept {
    if (const auto error = validate_native_file(range.input_, range.identity_, range.size_)) {
        return {.error_ = error, .file_error_ = true};
    }
    sigset_t mask;
    sigset_t previous;
    sigset_t pending;
    ::sigemptyset(&mask);
    ::sigaddset(&mask, SIGPIPE);
    if (const auto error = ::pthread_sigmask(SIG_BLOCK, &mask, &previous)) {
        return {.error_ = std::error_code(error, std::system_category())};
    }
    native_file_write_result result;
    if (::sigpending(&pending) != 0) {
        result.error_ = last_native_file_error();
    } else {
        auto offset = static_cast<off_t>(range.offset_);
        ssize_t sent = 0;
        do {
            sent = ::sendfile(output, range.input_, &offset, (std::min)(range.length_, std::size_t{1024 * 1024}));
        } while (sent < 0 && errno == EINTR);
        if (sent > 0) {
            result.bytes_ = static_cast<std::size_t>(sent);
        } else if (sent == 0) {
            result.error_ = std::make_error_code(range.identity_.requires_validation() ? std::errc::state_not_recoverable : std::errc::io_error);
            result.file_error_ = true;
        } else if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP && errno != EPERM) {
            result.error_ = std::error_code{errno, asio::error::get_system_category()};
        }
        if (!::sigismember(&pending, SIGPIPE)) {
            const timespec no_wait{};
            while (::sigtimedwait(&mask, nullptr, &no_wait) < 0 && errno == EINTR) {
            }
        }
    }
    ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return result;
}

// Pins one socket for the whole transfer. A zero-byte success alone grants
// permission to fall back. The caller owns the write phase: queueing,
// EAGAIN waits and retries share its two clocks.
struct native_file_writer final {
    asio::ip::tcp::socket& socket_;
    const worker_ref& worker_;
    const stop_token& stop_;
    connection_scanner::entry& progress_;
    response_send_tracker& tracker_;
    SSL* ktls_ssl_{nullptr};
    native_file_descriptor output_{};
    operation_abort_source interrupts_{};

    [[nodiscard]] task<native_file_write_result> write_some(response_file_source::native_range range) &;
};

task<native_file_write_result> native_file_writer::write_some(response_file_source::native_range range) & {
    if (!std::in_range<off_t>(range.offset_) || range.length_ > static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)()) - range.offset_) {
        co_return native_file_write_result{.error_ = std::make_error_code(std::errc::value_too_large), .file_error_ = true};
    }
    const auto deadline = progress_.write_deadline();
    // The joined job borrows the input until it completes. Duplicate the
    // output so a close cannot recycle its number under a running syscall.
    if (!output_) {
        output_ = native_file_descriptor(::fcntl(socket_.native_handle(), F_DUPFD_CLOEXEC, 0));
        if (!output_) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
                co_return native_file_write_result{};
            }
            co_return native_file_write_result{.error_ = last_native_file_error()};
        }
    }
    native_file_write_result written;
    for (;;) {
        auto send_range = range;
        if (ktls_ssl_ != nullptr) {
            const std::size_t allowed = remaining_ktls_write_bytes(*ktls_ssl_, send_range.length_);
            if (allowed == 0) {
                co_return native_file_write_result{.error_ = make_tls_record_limit_error()};
            }
            send_range.length_ = allowed;
        }
        {
            const auto sending = tracker_.file_io();
            const auto result = co_await run_blocking_joined(worker_, [out = output_.get(), send_range] {
                return send_file_some(out, send_range);
            }, {.timeout_ = deadline.timeout(), .stop_token_ = stop_});
            switch (result.status()) {
                case blocking_status::queue_full:
                case blocking_status::unavailable:
                case blocking_status::pool_stopped:
                    written = {};
                    break;
                case blocking_status::timed_out:
                    written.error_ = std::make_error_code(std::errc::timed_out);
                    break;
                case blocking_status::worker_stopping:
                case blocking_status::cancelled:
                    written.error_ = asio::error::operation_aborted;
                    break;
                default:
                    written = result.value();
                    break;
            }
        }
        if (ktls_ssl_ != nullptr && written.bytes_ != 0) {
            const std::size_t records = (written.bytes_ + server_tls_max_record_plaintext_bytes - 1) / server_tls_max_record_plaintext_bytes;
            if (!charge_ktls_outgoing_records(*ktls_ssl_, records) && !written.error_) {
                written.error_ = make_tls_record_limit_error();
            }
        }
        // A claimed job can finish between cancellation and resumption.
        // Publish its irrevocable prefix before any abort freezes progress.
        tracker_.written(written.bytes_);
        if (auto* lifecycle = progress_.lifecycle(); lifecycle && !written.file_error_) {
            lifecycle->note_transport_write(written.bytes_, written.error_);
            lifecycle->note_error(written.error_);
        }
        if (written.error_ == std::errc::timed_out || deadline.expired()) {
            break;
        }
        if (!socket_.is_open() || stop_.stop_requested() || !worker_.accepting()) {
            co_return native_file_write_result{.error_ = asio::error::operation_aborted, .bytes_ = written.bytes_};
        }
        if (written.error_ != asio::error::would_block && written.error_ != asio::error::try_again) {
            co_return written;
        }
        // A peer FIN may stop the request without closing the socket. Cancel
        // just the readiness wait, leaving the concurrent read lane alone.
        const auto waiting = tracker_.backpressure();
        asio::cancellation_signal cancellation;
        try {
            const operation_abort_guard guard(interrupts_, worker_, {.timeout_ = deadline.timeout(), .stop_token_ = stop_}, &cancellation, [](void* raw) noexcept {
                static_cast<asio::cancellation_signal*>(raw)->emit(asio::cancellation_type::terminal);
            }, "HTTP response file capacity");
            guard.throw_if_interrupted();
            const auto completion = co_await wait_for_http1_output(socket_, cancellation.slot());
            guard.throw_if_interrupted();
            if (deadline.expired()) {
                break;
            }
            if (completion.code()) {
                co_return native_file_write_result{.error_ = completion.code()};
            }
        } catch (const std::system_error& error) {
            if (error.code() == std::errc::timed_out) {
                break;
            }
            if (error.code() != std::errc::operation_canceled) {
                throw;
            }
            co_return native_file_write_result{.error_ = error.code()};
        }
    }
    if (socket_.is_open()) {
        progress_.expire_write();
    }
    co_return native_file_write_result{.error_ = std::make_error_code(std::errc::timed_out), .bytes_ = written.bytes_};
}
#endif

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
task<http_response_file_write_result> write_http_response_file(asio::ip::tcp::socket& socket, std::string_view head, native_file_type input, http_response_file_view file, connection_scanner::entry& progress, response_send_tracker& tracker) {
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
        auto next_send = (std::min)(remaining, max_transmit_file_bytes);
        if (next_send == remaining && remaining > 1) {
            next_send = remaining - 1;
        }
        TRANSMIT_FILE_BUFFERS buffers{};
        buffers.Head = const_cast<char*>(head.data());
        buffers.HeadLength = static_cast<DWORD>(head.size());
        const auto waiting = tracker.backpressure();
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
        const auto head_sent = (std::min)(sent, static_cast<std::uint64_t>(head.size()));
        const auto file_sent = sent - head_sent;
        tracker.written(static_cast<std::size_t>((std::min)(file_sent, remaining)));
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

void http1_deferred_access_log::defer(std::size_t head_end, const http_request& request, ip_address client_address, std::chrono::steady_clock::time_point start, http_status_code status, const request_io_metrics& io_metrics, const response_send_tracker& tracker, std::string_view route_pattern, std::span<const access_log_attribute> attributes) {
    const auto method = request.method();
    const auto path = request.path();
    const auto text_begin = text_.size();
    std::size_t attr_text_bytes = 0;
    for (const auto& attr : attributes) {
        attr_text_bytes += attr.key_.size() + attr.value_.size();
    }
    const auto required_text = text_begin + method.size() + path.size() + route_pattern.size() + attr_text_bytes;
    if (required_text > text_.capacity()) {
        text_.reserve((std::max)(required_text, (std::max)(std::size_t{256}, text_.capacity() * 2)));
    }
    text_.append(method);
    text_.append(path);
    text_.append(route_pattern);
    const auto attr_begin = attributes_.size();
    if (!attributes.empty()) {
        if (attributes_.size() + attributes.size() > attributes_.capacity()) {
            attributes_.reserve((std::max)(attributes_.size() + attributes.size(), attributes_.capacity() * 2));
        }
        for (const auto& attr : attributes) {
            const auto key_offset = text_.size();
            text_.append(attr.key_);
            const auto value_offset = text_.size();
            text_.append(attr.value_);
            attributes_.push_back({
                .key_offset_ = key_offset,
                .key_bytes_ = attr.key_.size(),
                .value_offset_ = value_offset,
                .value_bytes_ = attr.value_.size(),
            });
        }
    }
    if (entries_.size() == entries_.capacity()) {
        entries_.reserve((std::max)(std::size_t{8}, entries_.capacity() * 2));
    }
    entries_.push_back({
        .head_end_ = head_end,
        .text_begin_ = text_begin,
        .method_bytes_ = method.size(),
        .path_bytes_ = path.size(),
        .route_pattern_bytes_ = route_pattern.size(),
        .attr_begin_ = attr_begin,
        .attr_count_ = attributes.size(),
        .client_address_ = client_address,
        .start_ = start,
        .io_metrics_ = io_metrics,
        .tracker_ = tracker,
        .known_method_ = request.known_method(),
        .protocol_version_ = request.protocol_version(),
        .status_ = status,
    });
}

void http1_deferred_access_log::complete(const access_log_sink& access_log, ip_address remote_address, std::size_t written) noexcept {
    const std::string_view text = text_;
    std::array<access_log_attribute, request_log_attributes::max_attributes> attr_views{};
    for (auto& entry : entries_) {
        if (entry.head_end_ > written) {
            break;
        }
        const auto expected = *entry.tracker_.snapshot().expected_body_bytes_;
        const auto delivered = (std::min<std::uint64_t>)(written - entry.head_end_, expected);
        entry.tracker_.written(static_cast<std::size_t>(delivered));
        entry.tracker_.finish(delivered == expected);
        const auto fields = text.substr(entry.text_begin_);
        const auto attr_count = (std::min)(entry.attr_count_, attr_views.size());
        for (std::size_t i = 0; i < attr_count; ++i) {
            const auto& stored = attributes_[entry.attr_begin_ + i];
            attr_views[i] = access_log_attribute{
                .key_ = text.substr(stored.key_offset_, stored.key_bytes_),
                .value_ = text.substr(stored.value_offset_, stored.value_bytes_),
            };
        }
        access_log.invoke(access_log_record_access::make({
            .method_ = fields.substr(0, entry.method_bytes_),
            .known_method_ = entry.known_method_,
            .path_ = fields.substr(entry.method_bytes_, entry.path_bytes_),
            .protocol_version_ = entry.protocol_version_,
            .remote_address_ = remote_address,
            .client_address_ = entry.client_address_,
            .status_ = entry.status_,
            .duration_micros_ = access_log_record_access::duration_since(entry.start_),
            .outbound_io_ = entry.io_metrics_.entries(),
            .send_progress_ = entry.tracker_.snapshot(),
            .route_pattern_ = fields.substr(entry.method_bytes_ + entry.path_bytes_, entry.route_pattern_bytes_),
            .attributes_ = std::span<const access_log_attribute>(attr_views.data(), attr_count),
        }));
    }
    reset();
}

void http1_deferred_access_log::reset() noexcept {
    entries_.clear();
    attributes_.clear();
    if (entries_.capacity() > retained_deferred_access_entries) {
        std::vector<entry_type>(entries_.get_allocator()).swap(entries_);
    }
    if (attributes_.capacity() > retained_deferred_access_entries * 4) {
        std::vector<deferred_attribute>(attributes_.get_allocator()).swap(attributes_);
    }
    http_clear_string_retaining_small(text_);
}

http1_response_write_start start_response_write(http_response_head_buffer& output, const http_response& response, const http1_response_head_plan& response_plan, std::size_t hold_limit, bool coalesce_for_tls) {
    if (const auto appended = append_http1_response_head(response, output, response_plan, detail::current_http_date_seconds()); !appended) {
        throw make_http1_response_head_exception(appended.error());
    }
    http1_response_write_start start;
    start.head_bytes_ = output.view().size();
    if (response.has_segmented_body()) {
        return start;
    }

    auto body = response_plan.send_body() ? response.body() : std::string_view{};
    if (!body.empty() && response.shared_body() == nullptr) {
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

http1_file_response_body::http1_file_response_body(const http_response& response, const response_file_io& file_io, [[maybe_unused]] const server_byte_stream& stream, response_send_tracker& tracker) :
    source_(response, file_io),
    tracker_(tracker),
    has_file_(response.has_external_body())
#if defined(_WIN32)
    ,
    transmit_file_(transmit_candidate(response, stream.is_tls()))
#endif
{
#if defined(__linux__)
    if (has_file_ && (!stream.is_tls() || stream.ktls_send()) && stream.raw_socket().non_blocking() && response.body_segment_count() == 1) {
        const auto segment = response.body_segment(0);
        if (const auto* external = segment.external()) {
            if (const auto file = extract_response_file_view(*external)) {
                // A checked handle can be validated before sending the head.
                // Preserve preflight of the first read for unchecked slices:
                // a short file must still be replaceable with an error response.
                open_before_transmit_ = file->identity().requires_validation() && file->length() != 0;
                transmit_ = open_before_transmit_ || file->length() > response_file_read_ahead_bytes;
            }
        }
    }
#endif
}

task<bool> http1_file_response_body::start(const http1_response_head_plan& response_plan) {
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
    const auto reading = tracker_.file_io(has_file_);
#if defined(__linux__)
    if (open_before_transmit_) {
        auto first = source_.open_first();
        if (const auto* ready = std::get_if<bool>(&first)) {
            co_return *ready;
        }
        co_return co_await std::move(std::get<task<bool>>(first));
    }
#endif
    first_ = co_await source_.next();
    co_return first_.kind() != response_body_chunk::kind_type::failed;
}

task<http1_buffered_response_write_result> http1_file_response_body::finish(server_byte_stream& stream, http_response_head_buffer& head, const http1_response_head_plan& response_plan, const http1_response_write_start& start, connection_scanner::entry& progress) {
    const auto response_head_bytes = start.head_bytes_;
#if defined(_WIN32)
    if (!stream.is_tls() && transmit_) {
        const auto written = co_await write_http_response_file(stream.raw_socket(), head.view(), borrowed_native_file(*transmit_file_->opened_file()), *transmit_file_, progress, tracker_);
        co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, written.error_, written.head_written_ ? response_head_bytes : 0);
    }
#endif
    auto chunk = first_;
    auto prefix = head.view();
    for (;;) {
        std::array<asio::const_buffer, gather_limit> buffers{};
        std::size_t count = 0;
        if (!prefix.empty()) {
            buffers[count++] = asio::buffer(prefix);
        }
        if (chunk.kind() == response_body_chunk::kind_type::data) {
            buffers[count++] = asio::buffer(chunk.bytes());
            while (count < buffers.size()) {
                const auto adjacent = source_.take_next_memory();
                if (adjacent.empty()) {
                    break;
                }
                buffers[count++] = asio::buffer(adjacent);
            }
        }
        const auto written = co_await server_byte_stream_gather_write(stream, buffers, tracker_, prefix.size(), (std::numeric_limits<std::size_t>::max)(), count);
        if (written.error_ || !response_plan.send_body()) {
            co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, written.error_, prefix.empty() ? response_head_bytes : written.bytes_);
        }
        prefix = {};
        progress.begin_next_write();
        auto slice_left = response_file_read_ahead_bytes;
#if defined(__linux__)
        if (std::exchange(transmit_, false)) {
            const auto& io = source_.io();
            SSL* const ktls_ssl = stream.ktls_send() ? stream.tls().native_handle() : nullptr;
            native_file_writer sender{stream.raw_socket(), io.worker_, io.stop_, progress, tracker_, ktls_ssl};
            for (;;) {
                const auto range = source_.pending_native_range(slice_left);
                if (!range) {
                    co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, {}, response_head_bytes);
                }
                const auto sent = co_await sender.write_some(*range);
                source_.consume_native(sent.bytes_);
                if (sent.error_) {
                    if (sent.file_error_) {
                        transmit_failure_.emplace(response_file_failure::read_failed(sent.error_));
                    }
                    co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, sent.error_, response_head_bytes);
                }
                if (sent.bytes_ == 0) {
                    break;
                }
                // A short write renews the stall clock, not this slice's
                // completion deadline. The fallback consumes the same slice.
                slice_left -= sent.bytes_;
                if (slice_left == 0) {
                    progress.begin_next_write();
                    slice_left = response_file_read_ahead_bytes;
                }
            }
        }
#endif
        {
            const auto reading = tracker_.file_io(source_.file_io_pending());
            chunk = co_await source_.next(slice_left, progress.write_deadline());
        }
        if (chunk.kind() != response_body_chunk::kind_type::data) {
            const auto error = chunk.kind() == response_body_chunk::kind_type::failed ? std::make_error_code(std::errc::io_error) : std::error_code{};
            co_return classify_http1_buffered_response_write(response_plan, response_head_bytes, error, response_head_bytes);
        }
    }
}

const response_file_failure* http1_file_response_body::failure() const noexcept {
    if (const auto* failure = source_.failure()) {
        return failure;
    }
#if defined(_WIN32) || defined(__linux__)
    if (transmit_failure_) {
        return &*transmit_failure_;
    }
#endif
    return nullptr;
}

#if defined(_WIN32)
std::optional<http_response_file_view> http1_file_response_body::transmit_candidate(const http_response& response, bool is_tls) noexcept {
    if (!is_tls && !response.has_sequence_body()) {
        const auto file = response_file_view_from(response);
        if (file && file->length() > transmit_file_min_bytes && file->opened_file() != nullptr) {
            return file;
        }
    }
    return std::nullopt;
}
#endif

bool http1_response_output::start(std::string_view body, bool finish_connection) noexcept {
    body_ = body;
    written_ = {};
    if (!stream_.is_tls()) {
        const auto flags = finish_connection ? final_plain_tcp_send_flags : 0;
        const auto output = output_.view();
        const bool completed = body.empty() ? try_plain_tcp_sync_write(stream_.plain(), asio::buffer(output), output.size(), flags, written_.error_, written_.bytes_) : try_plain_tcp_sync_write(stream_.plain(), std::array<asio::const_buffer, 2>{asio::buffer(output), asio::buffer(body)}, output.size() + body.size(), flags, written_.error_, written_.bytes_);
        if (completed && !written_.error_ && finish_connection) {
            shutdown_http_connection_send(stream_.raw_socket());
        }
        return completed;
    }
#if !defined(_WIN32)
    if (stream_.ktls_send()) {
        const auto output = output_.view();
        const std::array<asio::const_buffer, 2> buffers{asio::buffer(output), asio::buffer(body)};
        const std::size_t count = body.empty() ? 1 : 2;
        return stream_.tls().try_sync_gather_write(std::span<const asio::const_buffer>(buffers.data(), count), output.size() + body.size(), written_.error_, written_.bytes_);
    }
#endif
    return false;
}

connection_write_outcome http1_response_output::complete() noexcept {
    deferred_access_.complete(access_log_, remote_address_, written_.bytes_);
    output_.reset();
    body_ = {};
    return written_;
}

task<std::error_code> http1_response_output::flush() {
    if (empty()) {
        co_return std::error_code{};
    }
    if (!start()) {
        const connection_scanner::entry::phase_scope caller_phase(progress_);
        const auto completion = co_await async_write_remaining();
        finish(completion.code(), completion.value());
    }
    co_return complete().error_;
}

http1_interim_response_sink::http1_interim_response_sink(server_byte_stream& stream, const http_request& request, http1_response_output& pending, connection_scanner::entry& scanner_entry, const worker_ref& worker) :
    stream_(stream),
    request_(request),
    pending_(pending),
    scanner_entry_(scanner_entry),
    output_(this, write, worker) {}

task<void> http1_interim_response_sink::write(void* raw, const http_interim_response_head& response) {
    auto& self = *static_cast<http1_interim_response_sink*>(raw);
    // A typical interim head fits the head buffer's inline storage; a
    // larger one is encoded again into heap storage of exactly its size.
    http_response_head_buffer head;
    std::optional<decltype(prepare_http1_interim_response_head(response, std::span<char>{}))> encoded_storage;
    encoded_storage.emplace(prepare_http1_interim_response_head(response, std::span<char>(head.stack_cursor(response_head_stack_bytes), response_head_stack_bytes)));
    if (const auto* error = std::get_if<http_response_head_error>(&*encoded_storage)) {
        throw make_http1_response_head_exception(*error);
    }
    if (const auto* too_small = std::get_if<http1_interim_response_buffer_too_small>(&*encoded_storage)) {
        const auto head_bytes = too_small->required_head_bytes();
        head.append_generated(head_bytes, [&](char* out) noexcept {
            encoded_storage.emplace(prepare_http1_interim_response_head(response, std::span<char>(out, head_bytes)));
        });
        if (const auto* error = std::get_if<http_response_head_error>(&*encoded_storage)) {
            throw make_http1_response_head_exception(*error);
        }
    }
    // Validation returned http_response_head_error before any buffer was
    // touched; an exactly sized buffer always holds the prepared head.
    const auto* prepared = &std::get<prepared_http1_interim_response>(*encoded_storage);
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
    const auto completion = co_await self.stream_.write_all(asio::buffer(prepared->head()));
    if (completion.code()) {
        throw inbound_transport_error(completion.code(), "failed to write HTTP/1 interim response");
    }
}

response_stream_sink::response_stream_sink(http1_route_dispatch& dispatch, http_response_head_buffer& head, stream_body_reader& request_body, stop_source& request_stop, http1_request_connection_plan connection_plan, http1_request_body_consumption unread_consumption) noexcept :
    stream_(dispatch.stream_),
    head_(head),
    scanner_entry_(dispatch.scanner_entry_),
    worker_(dispatch.base_route_services_.worker()),
    request_sequence_(dispatch.request_sequence_),
    unread_consumption_(unread_consumption),
    request_body_(request_body),
    connection_plan_(connection_plan),
    compression_(*dispatch.options_.codecs_, *dispatch.tail_.coding_policy().selection(), dispatch.options_.compression()),
    state_(dispatch.tail_.send_tracker()),
    request_stop_(request_stop),
    request_pipelined_(dispatch.request_pipelined_) {
    request_body_.observe_completion(this, &arm_peer_monitor_on_body_completion);
}

void response_stream_sink::arm_peer_monitor() {
    if (peer_monitor_ || peer_monitor_retired_ || state_.ended() || state_.aborted() || request_body_.consumption() != http1_request_body_consumption::complete) {
        return;
    }
    peer_monitor_.emplace(stream_, worker_, request_stop_, request_pipelined_, request_body_.pipeline_size(), request_body_.inbound_buffers());
    try {
        peer_monitor_->start();
    } catch (...) {
        peer_monitor_.reset();
        throw;
    }
}

void response_stream_sink::retire_peer_monitor() noexcept {
    peer_monitor_retired_ = true;
    request_body_.observe_completion(nullptr, nullptr);
    if (peer_monitor_) {
        peer_monitor_->cancel();
    }
}

task<void> response_stream_sink::join_peer_monitor() {
    return peer_monitor_->join();
}

task<void> response_stream_sink::commit() {
    return commit_head(http_response_trailer_intent::none);
}

void response_stream_sink::ensure_peer_writable() const {
    if (peer_monitor_) {
        peer_monitor_->ensure_writable();
    }
}

void response_stream_sink::mark_write_failure(const std::error_code& error) noexcept {
    request_stop_.request_stop();
    if (peer_monitor_) {
        peer_monitor_->write_failed(error);
    }
    state_.mark_aborted();
}

void response_stream_sink::fail_write(const std::error_code& error, const char* what) {
    mark_write_failure(error);
    throw inbound_transport_error(error, what);
}

void response_stream_sink::bind_context(context* context_value) {
    state_.bind_context(context_value);
}

void response_stream_sink::release_context() noexcept {
    state_.release_context();
}

template <std::size_t buffer_count>
server_byte_stream_gather_write<buffer_count> response_stream_sink::write_to_stream(std::array<asio::const_buffer, buffer_count> buffers, std::size_t prefix, std::size_t body_bytes) {
    ensure_peer_writable();
    return server_byte_stream_gather_write<buffer_count>(stream_, buffers, state_.tracker(), prefix, body_bytes);
}

void response_stream_sink::coalesce_tls_frame(std::array<asio::const_buffer, 3>& buffers, std::string_view first, std::string_view second, std::string_view third) noexcept {
    if (!stream_.is_tls() || stream_.ktls_send()) {
        return;
    }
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

void response_stream_sink::arm_peer_monitor_on_body_completion(void* target) {
    static_cast<response_stream_sink*>(target)->arm_peer_monitor();
}

http1_response_stream_plan response_stream_sink::stream_plan() const {
    // A complete preread permits reuse even without an explicit read, but
    // a failed discard has a separate close verdict, sampled at commitment.
    const auto consumption = request_body_.consumption() == http1_request_body_consumption::complete ? http1_request_body_consumption::complete : unread_consumption_;
    return plan_http1_response_stream(context_access::request(state_.bound_context()), connection_plan_, request_sequence_.next_response_close_policy(), consumption);
}

task<void> response_stream_sink::send_response(http_response& response, http_buffered_response_write_plan plan) {
    ensure_peer_writable();
    const auto stream_plan_value = stream_plan();
    auto connection = stream_plan_value.request_connection_plan();
    if (stream_plan_value.close_policy() == http1_close_policy::close_after_response) {
        connection = connection.require_close();
    }
    const auto committed = commit_http1_final_response(response, connection);
    if (!committed) {
        throw make_http1_response_head_exception(committed.error());
    }
    const auto head_plan = plan_http1_buffered_response_head(plan, *committed);
    head_.reset();
    const auto start = start_response_write(head_, response, head_plan, 0, stream_.is_tls() && !stream_.ktls_send());
    std::optional<http1_file_response_body> file;
    if (response.has_segmented_body()) {
        const auto& services = context_access::services(state_.bound_context());
        file.emplace(response, response_file_io{worker_, services.stop_token(), services.file_io_timeout()}, stream_, state_.tracker());
        if (!(co_await file->start(head_plan))) {
            file->failure()->throw_error();
        }
        ensure_peer_writable();
    }
    connection_plan_ = *committed;
    arm_peer_monitor();
    state_.mark_committed(plan_http_response_stream_commit(head_plan.framing().kind(), stream_plan_value.request_method(), response.status(), http_response_trailer_intent::none));
    try {
        const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
        if (file) {
            const auto written = co_await file->finish(stream_, head_, head_plan, start, scanner_entry_);
            if (const auto* failure = file->failure()) {
                failure->throw_error();
            }
            if (written.error_) {
                fail_write(written.error_, "failed to write HTTP file response");
            }
        } else {
            const auto written = co_await write_to_stream(std::array<asio::const_buffer, 2>{asio::buffer(head_.view()), asio::buffer(start.body_)}, start.head_bytes_, (std::numeric_limits<std::size_t>::max)());
            if (written.error_) {
                fail_write(written.error_, "failed to write HTTP response");
            }
        }
        state_.mark_ended();
    } catch (...) {
        state_.mark_aborted();
        throw;
    }
}

task<void> response_stream_sink::commit_head(http_response_trailer_intent trailer_intent) {
    ensure_peer_writable();

    co_await commit_streaming_response_head(
        state_, compression_,
        [this] {
        ensure_peer_writable();
    },
        [this, trailer_intent](http_response&& response) {
        auto prepared_stream = prepare_http1_response_stream_head(std::move(response), stream_plan(), trailer_intent);
        if (!prepared_stream) {
            throw make_http1_response_head_exception(prepared_stream.error());
        }
        const auto& stream_head = *prepared_stream;
        compression_.activate(stream_head.commit_plan().body_plan());

        head_.reset();
        if (const auto appended = append_http1_response_head(stream_head.response(), head_, stream_head.response_head_plan(), detail::current_http_date_seconds()); !appended) {
            throw make_http1_response_head_exception(appended.error());
        }
        connection_plan_ = stream_head.connection_plan();
        framing_ = stream_head.response_head_plan().framing().kind();
        return stream_head.commit_plan();
    });
    arm_peer_monitor();
    // As in Pingora, a head declaring a non-empty Content-Length is not
    // sent alone: it stays in head_ and leaves with the first body bytes
    // in that write, which completes only once both reached the transport.
    // Every other head is sent now: unknown-length content may be produced
    // in real time, and a bodyless or empty message has already ended.
    if (framing_ == http1_framing_kind::known_length && !state_.ended() && state_.remaining() != 0) {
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
    if (state_.ended()) {
        state_.mark_ended();
    }
}

task<sleep_status> response_stream_sink::sleep(timeout_duration duration, stop_token stop_token_value) {
    state_.ensure_body_allowed();
    // Adapt Core's sleep_operation to the stream's cold task contract.
    co_return co_await sleep_for(worker_, duration, std::move(stop_token_value));
}

task<void> response_stream_sink::write(std::string_view chunk, const shared_bytes* shared) {
    ensure_peer_writable();
    state_.ensure_body_allowed();
    if (chunk.empty() || !compression_.active()) {
        return write_encoded(chunk, shared == nullptr);
    }
    return compression_.write(chunk, state_, [this](std::string_view encoded) {
        return write_encoded(encoded);
    });
}

task<std::size_t> response_stream_sink::write_file_some([[maybe_unused]] int fd, [[maybe_unused]] std::uint64_t offset, [[maybe_unused]] std::size_t length) {
    ensure_peer_writable();
    state_.ensure_body_allowed();
#if defined(__linux__)
    auto& socket = stream_.raw_socket();
    if (framing_ != http1_framing_kind::known_length || compression_.active() || (stream_.is_tls() && !stream_.ktls_send()) || !head_.view().empty() || !socket.non_blocking() || length == 0) {
        co_return 0;
    }
    if (length > *state_.remaining()) {
        state_.mark_aborted();
        throw std::length_error("HTTP/1 response exceeds Content-Length");
    }
    const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
    const auto stop = request_stop_.token();
    SSL* const ktls_ssl = stream_.ktls_send() ? stream_.tls().native_handle() : nullptr;
    native_file_writer sender{socket, worker_, stop, scanner_entry_, state_.tracker(), ktls_ssl};
    const auto written = co_await sender.write_some({fd, offset, length});
    state_.submitted(written.bytes_);
    if (written.error_) {
        fail_write(written.error_, "failed to send HTTP response file");
    }
    ensure_peer_writable();
    co_return written.bytes_;
#else
    co_return 0;
#endif
}

task<std::size_t> response_stream_sink::wait_writable() {
    ensure_peer_writable();
    state_.ensure_body_allowed();
    const auto remaining = state_.remaining();
    if (remaining == 0) {
        co_return std::size_t{0};
    }
    const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
    const auto waiting = state_.tracker().backpressure();
    const auto completion = co_await wait_for_http1_output(stream_.raw_socket());
    if (completion.code()) {
        fail_write(completion.code(), "failed to wait for HTTP response capacity");
    }
    ensure_peer_writable();
    const auto hint = http_streaming_response_compression::input_slice_bytes;
    co_return remaining && *remaining < hint ? static_cast<std::size_t>(*remaining) : hint;
}

task<void> response_stream_sink::writev(std::span<const outbound_bytes> chunks) {
    ensure_peer_writable();
    state_.validate_batch(chunks);
    if (compression_.active()) {
        for (const auto& chunk : chunks) {
            if (!chunk.empty()) {
                co_await write(chunk.text(), chunk.shared());
            }
        }
        co_return;
    }
    while (!chunks.empty()) {
        // Reserve one slot each for the head/chunk size and the terminator.
        std::array<asio::const_buffer, gather_limit> buffers{};
        std::size_t size = 0;
        for (std::size_t i = 1; i + 1 < buffers.size() && !chunks.empty();) {
            const auto text = chunks.front().text();
            chunks = chunks.subspan(1);
            if (!text.empty()) {
                buffers[i++] = asio::buffer(text);
                size += text.size();
            }
        }
        if (size != 0) {
            co_await write_frame(buffers, size, false);
        }
    }
}

task<void> response_stream_sink::write_encoded(std::string_view chunk, bool coalesce) {
    return write_frame(std::array<asio::const_buffer, 3>{{{}, asio::buffer(chunk), {}}}, chunk.size(), coalesce);
}

template <std::size_t buffer_count>
task<void> response_stream_sink::write_frame(std::array<asio::const_buffer, buffer_count> buffers, std::size_t size, bool coalesce) {
    if (size == 0) {
        co_return;
    }
    const auto payload = plan_stream_payload(framing_, state_.remaining().value_or(0), size, !head_.view().empty());
    if (payload == http1_stream_payload::overrun) {
        state_.mark_aborted();
        throw std::length_error("HTTP/1 response exceeds Content-Length");
    }
    std::optional<http1_chunk_header> chunk_header;
    if (payload == http1_stream_payload::head_and_data) {
        buffers.front() = asio::buffer(head_.view());
    } else if (payload == http1_stream_payload::chunk) {
        chunk_header.emplace(size);
        buffers.front() = asio::buffer(chunk_header->view());
        buffers.back() = asio::buffer(http1_chunk_data_terminator);
    }
    const auto prefix = buffers.front().size();
    if constexpr (buffer_count == 3) {
        const auto frame_bytes = prefix + size;
        if (coalesce && (payload == http1_stream_payload::chunk || (payload == http1_stream_payload::head_and_data && frame_bytes > tls_gather_coalesce_threshold && frame_bytes <= server_tls_max_record_plaintext_bytes))) {
            const auto chunk = std::string_view(static_cast<const char*>(buffers[1].data()), size);
            if (chunk_header) {
                coalesce_tls_frame(buffers, chunk_header->view(), chunk, http1_chunk_data_terminator);
            } else {
                coalesce_tls_frame(buffers, head_.view(), chunk, {});
            }
        }
    }
    const connection_scanner::entry::phase_scope write_phase(scanner_entry_, connection_scanner::phase::writing);
    const auto result = co_await write_to_stream(buffers, prefix, size);
    if (result.error_) {
        fail_write(result.error_, "failed to write HTTP response stream body");
    }
    state_.submitted(size);
    if (payload == http1_stream_payload::head_and_data) {
        head_.reset();
    }
}

task<void> response_stream_sink::end(http_field_snapshot trailers) {
    const auto step = state_.plan_finish(!trailers.view().empty());
    if (step == response_stream_state::finish_step::complete) {
        co_return;
    }
    ensure_peer_writable();

    http_response_trailer_intent trailer_intent = http_response_trailer_intent::none;
    http_clear_string_retaining_small(trailers_);
    if (!trailers.view().empty()) {
        // The wire buffer is the only owner needed across the first suspension.
        const auto fields = std::move(trailers);
        const auto trailer_section = validate_http_response_trailers(fields.view());
        trailer_intent = response_trailer_intent(trailer_section);
        append_http1_response_trailers(trailers_, trailer_section);
    }

    if (step == response_stream_state::finish_step::commit_head) {
        co_await commit_head(trailer_intent);
        ensure_peer_writable();
        if (state_.ended()) {
            co_return;
        }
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
        if (state_.remaining() != 0) {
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

task<http1_session_request_completion> dispatch_http_response_stream_route(http1_route_dispatch d, http_response_head_buffer& response_head, std::size_t head_bytes, const resolved_route& resolved, std::string_view request_bytes, protocol_byte_limit body_limit_value) {
    const auto body_and_pipeline = http_body_and_pipeline(head_bytes, request_bytes);
    http1_request_body_route_state body_state;
    const auto body_setup_failure = try_prepare_http1_request_body_route(body_state, d, body_limit_value, body_and_pipeline);
    if (body_setup_failure != nullptr) {
        co_return co_await complete_failed_http_route(d.scanner_entry_, body_setup_failure, d.parsed_, d.routes_, d.base_route_services_, d.response_);
    }
    // A body that arrived in full with the head does not cost the stream its
    // reuse even if the handler never reads it: completion consumes it
    // without I/O.
    const auto unread_body_consumption = buffered_request_body_bytes(d.parsed_.body_plan(), body_and_pipeline, body_limit_value) ? http1_request_body_consumption::complete : http1_request_body_consumption::incomplete;
    d.base_route_services_ = body_state.with_body(d.base_route_services_);
    // The client closing the connection while the handler waits, or a failed
    // write, stops the request: context::stop_token() combines it with the
    // worker's stop, so every framework wait of the handler observes it.
    stop_source peer_stop;
    const stop_group request_stop{d.base_route_services_.stop_token(), peer_stop.token()};
    const auto request_stop_token = request_stop.token();
    d.base_route_services_.io().bind_stop_token(request_stop_token, peer_stop);
    response_stream_sink response_sink(d, response_head, body_state.reader(), peer_stop, d.parsed_.connection_plan(), unread_body_consumption);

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
        auto response_stream = make_response_stream_channel(response_sink, d.tail_, d.options_, d.routes_);
        const auto peer_aborted = [&response_sink]() noexcept {
            return response_sink.peer_aborted();
        };
        dispatched.emplace(co_await dispatch_response_stream_with(response_stream, response_sink.state(), d.routes_, d.parsed_.request(), resolved, d.base_route_services_, peer_aborted));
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
            const auto* reported_failure = dispatched ? std::get_if<response_stream_failed_after_commit>(&*dispatched) : nullptr;
            if (escaped_failure != nullptr || reported_failure != nullptr) {
                const auto prior_failure = escaped_failure != nullptr ? escaped_failure : reported_failure->exception_;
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
            try {
                std::rethrow_exception(escaped_failure);
            } catch (const inbound_buffer_limit_error&) {
                // The peer monitor could not retain more input before commit.
            }
            co_return co_await complete_failed_http_route(d.scanner_entry_, escaped_failure, d.parsed_, d.routes_, d.base_route_services_, d.response_);
        }
        dispatched.emplace(response_stream_failed_after_commit{committed_response_stream_status(response_sink), std::move(escaped_failure)});
    }
    auto& result_value = *dispatched;

    if (const auto* failed = std::get_if<response_stream_failed_after_commit>(&result_value)) {
        if (auto* lifecycle = d.base_route_services_.connection_lifecycle_value()) {
            lifecycle->note_exception(failed->exception_);
        }
        d.options_.connection_failure_.invoke(d.base_route_services_.remote_address(), failed->exception_);
        co_return http1_session_request_completion::make_truncated_stream(response_sink.connection_plan(), failed->status_);
    }
    // The cancelled read can deliver a peer end after dispatch already
    // returned. Classify only after joining, when its final result is known.
    if (std::holds_alternative<response_stream_aborted_before_commit>(result_value) || std::holds_alternative<response_stream_aborted_after_commit>(result_value) || response_sink.peer_aborted()) {
        if (!response_sink.committed()) {
            throw inbound_transport_error(asio::error::eof, "HTTP response stream aborted before commit");
        }
        co_return http1_session_request_completion::make_truncated_stream(response_sink.connection_plan(), committed_response_stream_status(response_sink));
    }

    if (auto* recovered = std::get_if<response_stream_recovered_failure>(&result_value)) {
        d.base_route_services_.set_connection_close_reason(connection_close_reason::handler_error);
        d.response_ = std::move(recovered->response_);
        d.scanner_entry_.touch();
        co_return close_with_framework_response(d.response_, d.parsed_.connection_plan());
    }
    auto& body_reader_value = body_state.reader();
    body_reader_value.consume_buffered_body();
    if (auto* route_response = std::get_if<response_stream_route_response>(&result_value)) {
        d.response_ = std::move(route_response->response_);
        d.scanner_entry_.touch();
        co_return complete_successful_http_body_route(d.scanner_entry_, d.response_, d.parsed_.connection_plan(), d.request_sequence_, body_reader_value.consumption(), [&] {
            return body_reader_value.take_pipeline(request_bytes.size(), response_sink.take_monitored_pipeline());
        });
    }

    // Only the completed committed alternative remains.
    const auto committed_status = std::get<response_stream_completed>(result_value).status_;

    auto connection_plan = d.request_sequence_.complete_committed_response(response_sink.connection_plan());
    // A reusable head promised a body read in full or buffered in full; a
    // read the handler failed after commit breaks that promise, so the
    // connection closes after the stream instead.
    if (body_reader_value.consumption() != http1_request_body_consumption::complete) {
        connection_plan = connection_plan.require_close();
    }
    if (connection_plan.close_policy() != http1_close_policy::allow_reuse) {
        co_return http1_session_request_completion::make_committed_stream(connection_plan, committed_status, head_bytes);
    }
    // What followed the body is the next request, in the read buffer or in
    // the reader's own over-read.
    auto pipeline = body_reader_value.take_pipeline(request_bytes.size(), response_sink.take_monitored_pipeline());
    if (pipeline.owned_input_) {
        co_return http1_session_request_completion::make_committed_stream_pipeline_restore(connection_plan, committed_status, std::move(*pipeline.owned_input_));
    }
    co_return http1_session_request_completion::make_committed_stream(connection_plan, committed_status, pipeline.consumed_bytes_);
}

task<std::error_code> write_http1_upgrade_response_head(server_byte_stream& stream, const http_request_expectations& expectations, http_status_code status, std::string_view head, connection_scanner::entry& scanner_entry) {
    std::array<char, 64> continue_bytes;
    const auto continue_head = prepare_upgrade_continue_head(expectations, status, continue_bytes);
    const std::array<asio::const_buffer, 2> buffers{asio::buffer(continue_head), asio::buffer(head)};
    const connection_scanner::entry::write_scope write_stall_clock(scanner_entry);
    const auto written = co_await stream.write_all(buffers);
    co_return written.code();
}

task<std::error_code> write_http1_upgrade_response_head(server_byte_stream& stream, const http_request_expectations& expectations, http_status_code status, const http1_websocket_handshake_plan* head, connection_scanner::entry& scanner_entry) {
    std::array<char, 64> continue_bytes;
    const auto continue_head = prepare_upgrade_continue_head(expectations, status, continue_bytes);
    // Keep ordinary handshakes inline; overflow stores descriptors, not bytes.
    std::array<asio::const_buffer, 64> inline_buffers;
    std::vector<asio::const_buffer> overflow;
    std::size_t used = 0;
    const auto append = [&](std::string_view part) {
        if (part.empty()) {
            return;
        }
        if (overflow.empty() && used < inline_buffers.size()) {
            inline_buffers[used++] = asio::buffer(part);
            return;
        }
        if (overflow.empty()) {
            overflow.reserve(inline_buffers.size() * 2);
            overflow.insert(overflow.end(), inline_buffers.begin(), inline_buffers.end());
        }
        overflow.push_back(asio::buffer(part));
    };
    append(continue_head);
    head->for_each_response_part(append);
    const auto buffers = overflow.empty() ? std::span<const asio::const_buffer>(inline_buffers.data(), used) : std::span<const asio::const_buffer>(overflow);
    const connection_scanner::entry::write_scope write_stall_clock(scanner_entry);
    const auto written = co_await stream.write_all(buffers);
    co_return written.code();
}

bool try_coalesce_tls_frame(http_response_head_buffer& output, std::initializer_list<std::string_view> parts) noexcept {
    std::size_t total = 0;
    for (const auto part : parts) {
        total += part.size();
    }
    try {
        output.reserve_additional(total);
    } catch (const std::bad_alloc&) {
        return false;
    }
    for (const auto part : parts) {
        output.append(part);
    }
    return true;
}

std::invalid_argument make_http1_response_head_exception(::ruvia::http_response_head_error error) {
    switch (error) {
        case ::ruvia::http_response_head_error::response_plan_mismatch:
            return std::invalid_argument("HTTP/1 response write plan does not match response");
        case ::ruvia::http_response_head_error::invalid_state:
            return std::invalid_argument("HTTP/1 response head is not valid for the current state");
        case ::ruvia::http_response_head_error::closed:
            return std::invalid_argument("HTTP/1 connection is closed");
        case ::ruvia::http_response_head_error::peer_stream_limit_reached:
        case ::ruvia::http_response_head_error::invalid_message:
            return std::invalid_argument("HTTP/1 response head cannot be serialized");
    }
    return std::invalid_argument("HTTP/1 response head cannot be serialized");
}

}  // namespace ruvia::detail
