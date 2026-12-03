#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>

#include "asio_bridge.h"
#include "byte_view.h"
#include "connection_scanner.h"
#include "http1_connection_plan.h"
#include "http1_message_body.h"
#include "http1_session_internal.h"
#include "http1_session_state.h"
#include "http_error.h"
#include "http_io_buffer.h"
#include "http_request.h"
#include "http_request_body_failure.h"
#include "inbound_buffer.h"
#include "inbound_buffer_ops.h"
#include "io_operation.h"
#include "operation_options.h"
#include "server_socket_stream.h"
#include "stop_token.h"
#include "streaming.h"
#include "task.h"
#include "transport_stream_end.h"
#include "worker_ref.h"

namespace ruvia::detail {
namespace {

// Reclaim read storage beyond the header limit once the pending bytes fit the
// initial size. Amortized growth and handed-over pipelines can both exceed it.
constexpr std::size_t read_buffer_shrink_capacity_bytes = max_http_header_bytes;
constexpr std::size_t chunked_encoded_buffer_bytes = max_http_header_bytes;

[[noreturn]] void throw_request_body_too_large() {
    throw make_http_protocol_error(http_request_body_failure::too_large);
}

[[noreturn]] void throw_incomplete_request_body() {
    throw make_http_protocol_error(http_request_body_failure::incomplete);
}

// Reserves the next growth step of a known-length body whose first `filled`
// bytes have arrived: double them, at least known_length_min_read_bytes, never
// past the declared final size. Returns that final size, saturated at max_size().
[[nodiscard]] std::size_t reserve_known_length_growth(std::string& body, inbound_buffer_reservation& body_reservation, std::size_t filled, std::size_t remaining) {
    const auto final_size = remaining > body.max_size() - filled ? body.max_size() : filled + remaining;
    const auto doubled = filled > body.max_size() / 2 ? body.max_size() : filled * 2;
    const auto target_capacity = std::min(final_size, std::max(doubled, known_length_min_read_bytes));
    if (target_capacity > body.capacity()) {
        inbound_reserve(body, body_reservation, target_capacity);
    }
    return final_size;
}

// Publishes the running read's interrupt to the waits below it.
class read_interrupt_scope final {
public:
    read_interrupt_scope(const operation_interrupt*& slot, const operation_interrupt& interrupt) noexcept :
        slot_(slot) {
        slot_ = &interrupt;
    }
    ~read_interrupt_scope() {
        slot_ = nullptr;
    }
    read_interrupt_scope(const read_interrupt_scope&) = delete;
    read_interrupt_scope& operator=(const read_interrupt_scope&) = delete;

private:
    const operation_interrupt*& slot_;
};

}  // namespace

// Reserve the initial capacity before exposing the active work set.
connection_read_buffer::connection_read_buffer() noexcept {
    storage_.reserve(initial_read_buffer_bytes);
}

std::span<char> connection_read_buffer::prepare_read() & {
    if (storage_.size() >= max_http_header_bytes) {
        return {};
    }
    const auto remaining = max_http_header_bytes - storage_.size();
    auto space = storage_.prepare_spare();
    if (space.empty()) {
        // Storage may outgrow the protocol window to amortize a short consumed
        // prefix; only the bytes still allowed in that window are writable.
        (void)storage_.prepare(std::min(initial_read_buffer_bytes, remaining));
        space = storage_.prepare_spare();
    }
    return space.first(std::min(space.size(), remaining));
}

void connection_read_buffer::consume(std::size_t bytes) noexcept {
    if (bytes > storage_.size()) {
        std::terminate();
    }
    storage_.consume(bytes);
}

void connection_read_buffer::assign(std::string_view bytes) {
    storage_.clear();
    storage_.append(bytes);
}

void connection_read_buffer::complete_request(const http1_request_buffer_completion& completion) {
    if (const auto* compaction = completion.compaction()) {
        consume(compaction->consumed_bytes());
        return;
    }
    if (const auto* restore = completion.pipeline_restore()) {
        assign(restore->pipeline());
        return;
    }
    // A discarded buffer is valid only when the connection plan closes. The
    // session must never reach reusable cleanup with that alternative.
    std::terminate();
}

void connection_read_buffer::trim() {
    if (storage_.capacity() > read_buffer_shrink_capacity_bytes && storage_.size() <= initial_read_buffer_bytes) {
        storage_.shrink_to(initial_read_buffer_bytes);
    }
}

connection_work_set::connection_work_set(http_request_target_policy target_policy) :
    parsed_(http1_server_request_parser_options{.request_target_policy_ = target_policy}) {}

std::unique_ptr<connection_work_set> make_connection_work_set(http_request_target_policy target_policy) {
    return std::make_unique<connection_work_set>(target_policy);
}

bool skip_buffered_body(http1_body_decoder& decoder, std::string_view input, std::size_t& cursor) {
    decoder.discard_content();
    for (;;) {
        const auto result_value = decoder.decode(input.substr(cursor), {});
        cursor += result_value.consumed_bytes();
        if (result_value.holds<decode_complete>()) {
            return true;
        }
        if (!result_value.holds<http1_body_trailers>()) {
            return false;
        }
    }
}

std::optional<std::size_t> buffered_request_body_bytes(const http1_request_body_plan& body_plan, std::string_view body_and_pipeline, protocol_byte_limit body_limit) {
    const auto& framing = body_plan.framing();
    if (framing.kind() == http1_framing_kind::known_length) {
        const auto content_length = static_cast<std::size_t>(framing.content_length());
        return !body_limit.exceeds(content_length) && body_and_pipeline.size() >= content_length ? std::optional<std::size_t>(content_length) : std::nullopt;
    }
    if (framing.kind() != http1_framing_kind::chunked) {
        return std::size_t{0};
    }
    // Only the chunk framing is walked, so no transfer codec is constructed.
    http1_body_decoder decoder(http1_message_framing::chunked(), {.body_limit_ = body_limit});
    std::size_t cursor = 0;
    return skip_buffered_body(decoder, body_and_pipeline, cursor) ? std::optional<std::size_t>(cursor) : std::nullopt;
}

template <typename stream_type>
stream_body_reader<stream_type>::stream_body_reader(stream_type& stream, inbound_buffer_account* inbound_buffers, std::string_view initial_body_and_pipeline, http1_request_body_plan body_plan, protocol_byte_limit body_limit_value, connection_scanner::entry& scanner_entry, http_interim_response_output& interim_output, const worker_ref& worker) :
    stream_(stream),
    buffer_reservation_(inbound_buffers),
    transfer_output_reservation_(inbound_buffers),
    initial_body_and_pipeline_(initial_body_and_pipeline),
    body_plan_(body_plan),
    body_limit_(body_limit_value),
    body_decoder_(body_plan_.framing(), {.body_limit_ = body_limit_value}),
    scanner_entry_(scanner_entry),
    interim_output_(interim_output),
    worker_(worker),
    state_(body_plan_.framing().requires_consumption() ? state_type::active : state_type::finished) {
    const auto expectation_plan = body_plan_.expectation_plan(http_unsupported_expectation_policy::reject);
    continue_pending_ = expectation_plan == http_server_expectation_plan::send_continue;
}

template <typename stream_type>
void stream_body_reader<stream_type>::consume_buffered_body() {
    // Reads keep borrowing the initial view only while it still holds unread
    // body bytes; once they moved to buffer_, the rest needs socket input.
    if (state_ != state_type::active || initial_body_and_pipeline_.empty()) {
        return;
    }
    if (known_length()) {
        if (initial_body_and_pipeline_.size() >= declared_length()) {
            delivered_bytes_ = declared_length();
            mark_finished();
        }
        return;
    }
    // Chunked framing resumes where read_chunked() left the decoder, at
    // read_cursor_ in the borrowed view. The reader publishes no content
    // after this call.
    if (skip_buffered_body(body_decoder_, initial_body_and_pipeline_, read_cursor_)) {
        mark_finished();
    }
}

template <typename stream_type>
body_pipeline_handover stream_body_reader<stream_type>::take_pipeline(std::string& stash, std::string_view additional_pipeline) {
    // The body reader's suffix is either the tail of the connection read
    // buffer or its own over-read. A passive reader can add a later suffix:
    // in that case all three sources must outlive their readers, in order.
    const auto initial_pipeline = initial_pipeline_remainder();
    const auto buffered_pipeline = buffered_pipeline_remainder();
    body_pipeline_handover handover;
    if (buffered_pipeline.empty() && additional_pipeline.empty()) {
        handover.read_buffer_suffix_bytes_ = initial_pipeline.size();
    } else {
        stash.clear();
        stash.reserve(initial_pipeline.size() + buffered_pipeline.size() + additional_pipeline.size());
        stash.append(initial_pipeline);
        stash.append(buffered_pipeline);
        stash.append(additional_pipeline);
        handover.stashed_ = stash;
    }
    reset_pipeline_state();
    return handover;
}

template <typename stream_type>
std::size_t stream_body_reader<stream_type>::pipeline_size() const noexcept {
    return initial_pipeline_remainder().size() + buffered_pipeline_remainder().size();
}

template <typename stream_type>
task<std::optional<std::span<const std::byte>>> stream_body_reader<stream_type>::read(operation_options operation) {
    require_not_failed();
    operation_interrupt interrupt(interrupts_, worker_, operation, &read_cancellation_, &wake_read, "request body read");
    const read_interrupt_scope running(read_interrupt_, interrupt);
    try {
        if (chunked()) {
            if (continue_pending_) {
                co_await send_continue();
            }
            auto chunk = co_await read_chunked();
            if (!chunk) {
                mark_finished();
            }
            co_return chunk;
        }
        if (!known_length()) {
            co_return std::nullopt;
        }
        if (exceeds_limit(declared_length())) {
            throw_request_body_too_large();
        }
        if (continue_pending_) {
            co_await send_continue();
        }
        co_return co_await read_known_length(declared_length());
    } catch (...) {
        if (interrupt.interrupted()) {
            scanner_entry_.set_phase(connection_scanner::phase::idle);
        } else {
            state_ = state_type::failed;
        }
        throw;
    }
}

template <typename stream_type>
task<std::string_view> stream_body_reader<stream_type>::read_all(std::string& body, inbound_buffer_reservation& body_reservation, operation_options operation) {
    require_not_failed();
    operation_interrupt interrupt(interrupts_, worker_, operation, &read_cancellation_, &wake_read, "request body read");
    const read_interrupt_scope running(read_interrupt_, interrupt);
    try {
        if (known_length()) {
            const auto content_length = declared_length();
            if (state_ == state_type::finished) {
                if (body.empty() && delivered_bytes_ == 0 && initial_body_and_pipeline_.size() >= content_length) {
                    co_return initial_body_and_pipeline_.substr(0, content_length);
                }
                co_return std::string_view(body);
            }
            if (exceeds_limit(content_length)) {
                throw_request_body_too_large();
            }
            // A complete preread body borrows the connection buffer and needs
            // no I/O coroutine; preserve that borrow until the session retires it.
            if (delivered_bytes_ == 0 && initial_body_and_pipeline_.size() >= content_length) {
                mark_finished();
                co_return initial_body_and_pipeline_.substr(0, content_length);
            }
            const auto initial_body_bytes = std::min(content_length, initial_body_and_pipeline_.size());
            if (continue_pending_) {
                co_await send_continue();
            }

            // The initial segment is shorter than the body, so it is all body and no
            // pipelined bytes follow it; an earlier read() may also have left a
            // buffered remainder. Take both before reading the socket.
            const auto initial_unread = delivered_bytes_ < initial_body_bytes ? initial_body_bytes - delivered_bytes_ : std::size_t{0};
            const auto remaining_after_initial = content_length - delivered_bytes_ - initial_unread;
            const auto buffered_unread = read_cursor_ < buffer_.size() ? std::min(buffer_.size() - read_cursor_, remaining_after_initial) : std::size_t{0};
            const auto preread_unread = initial_unread + buffered_unread;
            if (preread_unread != 0) {
                const auto after_preread = body.size() + preread_unread;
                const auto remaining_after_preread = remaining_after_initial - buffered_unread;
                if (remaining_after_preread == 0) {
                    inbound_reserve(body, body_reservation, after_preread);
                } else {
                    (void)reserve_known_length_growth(body, body_reservation, after_preread, remaining_after_preread);
                }
            }
            if (initial_unread != 0) {
                body.append(initial_body_and_pipeline_.substr(delivered_bytes_, initial_unread));
                delivered_bytes_ = initial_body_bytes;
            }
            initial_body_and_pipeline_ = {};
            if (buffered_unread != 0) {
                body.append(buffer_.data() + read_cursor_, buffered_unread);
                read_cursor_ += buffered_unread;
                delivered_bytes_ += buffered_unread;
            }

            // Read the rest straight into the tail of `body`, never past the declared
            // length, so no bytes of a pipelined request are taken. Capacity starts at
            // min(declared length, known_length_min_read_bytes) and then grows
            // geometrically from what has actually arrived, so a peer that sends only
            // headers cannot make the declared Content-Length allocate past that floor.
            if (delivered_bytes_ < content_length) {
                scanner_entry_.set_phase(connection_scanner::phase::reading_payload);
            }
            auto filled = body.size();
            while (delivered_bytes_ < content_length) {
                const auto remaining_body = content_length - delivered_bytes_;
                if (filled == body.size()) {
                    const auto final_size = reserve_known_length_growth(body, body_reservation, filled, remaining_body);
                    inbound_resize(body, body_reservation, std::min(final_size, body.capacity()));
                }
                const auto writable = std::min(remaining_body, body.size() - filled);
                throw_if_read_interrupted_keeping(body, filled);
                auto read_completion = co_await ruvia::async_asio<std::size_t>([this, &body, filled, writable](auto handler) mutable {
                    stream_.async_read_some(asio::buffer(body.data() + filled, writable), asio::bind_cancellation_slot(read_cancellation_.slot(), std::move(handler)));
                });
                const auto ec = read_completion.code();
                const auto bytes_read = read_completion.value();
                if (ec == asio::error::operation_aborted) {
                    throw_if_read_interrupted_keeping(body, filled);
                }
                if (ec || bytes_read == 0) {
                    // The unread window never received bytes; it must not survive as body.
                    body.resize(filled);
                    throw_incomplete_request_body();
                }
                filled += bytes_read;
                delivered_bytes_ += bytes_read;
                scanner_entry_.touch();
            }
            mark_finished();
            co_return std::string_view(body);
        }
        if (!chunked()) {
            co_return std::string_view(body);
        }

        if (continue_pending_) {
            co_await send_continue();
        }
        const bool transfer_coded = !body_plan_.framing().transfer_codings().empty();
        while (auto chunk = co_await read_chunked()) {
            if (transfer_coded) {
                // The decoder already bounds decoded content by the limit.
                inbound_append(body, body_reservation, ::ruvia::as_chars(*chunk));
            } else {
                if (body_limit_.addition_exceeds(body.size(), chunk->size())) {
                    throw_request_body_too_large();
                }
                inbound_append(body, body_reservation, ::ruvia::as_chars(*chunk));
            }
        }
        mark_finished();
        co_return std::string_view(body);
    } catch (...) {
        if (interrupt.interrupted()) {
            scanner_entry_.set_phase(connection_scanner::phase::idle);
        } else {
            state_ = state_type::failed;
        }
        throw;
    }
}

template <typename stream_type>
void stream_body_reader<stream_type>::wake_read(void* raw) noexcept {
    static_cast<asio::cancellation_signal*>(raw)->emit(asio::cancellation_type::terminal);
}

template <typename stream_type>
void stream_body_reader<stream_type>::throw_if_read_interrupted_keeping(std::string& body, std::size_t filled) const {
    if (read_interrupt_ != nullptr && read_interrupt_->interrupted()) {
        body.resize(filled);
        read_interrupt_->throw_if_interrupted();
    }
}

template <typename stream_type>
void stream_body_reader<stream_type>::throw_if_read_interrupted() const {
    if (read_interrupt_ != nullptr) {
        read_interrupt_->throw_if_interrupted();
    }
}

template <typename stream_type>
task<void> stream_body_reader<stream_type>::send_continue() {
    co_await interim_output_.send_continue();
    continue_pending_ = false;
}

template <typename stream_type>
void stream_body_reader<stream_type>::require_not_failed() const {
    if (state_ == state_type::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
}

template <typename stream_type>
std::string_view stream_body_reader<stream_type>::initial_pipeline_remainder() const noexcept {
    if (initial_body_and_pipeline_.empty()) {
        return {};
    }
    if (chunked()) {
        return initial_body_and_pipeline_.substr(std::min(read_cursor_, initial_body_and_pipeline_.size()));
    }
    if (!known_length()) {
        return initial_body_and_pipeline_;
    }
    const auto initial_body_bytes = std::min(declared_length(), initial_body_and_pipeline_.size());
    return initial_body_and_pipeline_.substr(initial_body_bytes);
}

template <typename stream_type>
std::string_view stream_body_reader<stream_type>::buffered_pipeline_remainder() const noexcept {
    if (read_cursor_ >= buffer_.size()) {
        return {};
    }
    return std::string_view(buffer_.data() + read_cursor_, buffer_.size() - read_cursor_);
}

template <typename stream_type>
void stream_body_reader<stream_type>::reset_pipeline_state() noexcept {
    buffer_.clear();
    initial_body_and_pipeline_ = {};
    read_cursor_ = 0;
}

template <typename stream_type>
void stream_body_reader<stream_type>::materialize_initial_remainder(std::size_t extra_reserve) {
    if (initial_body_and_pipeline_.empty()) {
        return;
    }
    const auto remainder = initial_body_and_pipeline_.substr(std::min(read_cursor_, initial_body_and_pipeline_.size()));
    buffer_.clear();
    if (!remainder.empty() || extra_reserve != 0) {
        const auto hard_limit = chunked() ? chunked_encoded_buffer_bytes : body_limit_.read_ceiling();
        const auto target_reserve = extra_reserve > hard_limit - std::min(remainder.size(), hard_limit) ? hard_limit : remainder.size() + extra_reserve;
        if (target_reserve > buffer_.capacity()) {
            inbound_reserve(buffer_, buffer_reservation_, std::max(remainder.size(), target_reserve));
        }
        inbound_append(buffer_, buffer_reservation_, remainder);
    }
    initial_body_and_pipeline_ = {};
    read_cursor_ = 0;
}

template <typename stream_type>
task<void> stream_body_reader<stream_type>::read_more() {
    // Earlier body views are dead once more input is needed. Drop the consumed
    // prefix here; writable tail space is reused before compaction or growth.
    if (read_cursor_ != 0) {
        buffer_.consume(read_cursor_);
        read_cursor_ = 0;
    }
    const auto old_size = buffer_.size();
    const auto hard_limit = chunked() ? chunked_encoded_buffer_bytes : body_limit_.read_ceiling();
    if (old_size >= hard_limit) {
        throw_request_body_too_large();
    }
    const auto writable = std::min<std::size_t>(http_body_buffer_bytes, hard_limit - old_size);
    auto read_space = buffer_.prepare_spare();
    if (read_space.empty()) {
        read_space = inbound_prepare(buffer_, buffer_reservation_, writable);
    } else {
        read_space = read_space.first(std::min(writable, read_space.size()));
    }

    throw_if_read_interrupted();
    scanner_entry_.set_phase(connection_scanner::phase::reading_payload);
    auto read_completion = co_await ruvia::async_asio<std::size_t>([this, read_space](auto handler) mutable {
        stream_.async_read_some(asio::buffer(read_space), asio::bind_cancellation_slot(read_cancellation_.slot(), std::move(handler)));
    });
    const auto ec = read_completion.code();
    const auto bytes_read = read_completion.value();
    if (ec == asio::error::operation_aborted) {
        throw_if_read_interrupted();
    }
    if (ec || bytes_read == 0) {
        throw_incomplete_request_body();
    }
    buffer_.commit(bytes_read);
    scanner_entry_.touch();
}

template <typename stream_type>
task<std::optional<std::span<const std::byte>>> stream_body_reader<stream_type>::read_known_length(std::size_t content_length) {
    if (state_ == state_type::finished) {
        co_return std::nullopt;
    }
    if (exceeds_limit(content_length)) {
        throw_request_body_too_large();
    }
    if (content_length == 0 || delivered_bytes_ == content_length) {
        mark_finished();
        co_return std::nullopt;
    }

    const auto initial_body_bytes = std::min(content_length, initial_body_and_pipeline_.size());
    if (delivered_bytes_ < initial_body_bytes) {
        const auto remaining_body = content_length - delivered_bytes_;
        const auto available = initial_body_bytes - delivered_bytes_;
        const auto chunk_bytes = std::min(available, remaining_body);
        auto chunk = initial_body_and_pipeline_.substr(delivered_bytes_, chunk_bytes);
        delivered_bytes_ += chunk_bytes;
        if (delivered_bytes_ == content_length) {
            mark_finished();
        }
        co_return ::ruvia::as_bytes(chunk);
    }

    // The initial segment is now fully consumed as body: a partial-body prefix
    // cannot be followed by pipelined bytes, so the whole borrowed view was
    // body. Drop it before reading into buffer_, so read_cursor_ addresses
    // buffer_ (mirrors the chunked path's materialize_initial_remainder()).
    if (initial_body_bytes == initial_body_and_pipeline_.size()) {
        initial_body_and_pipeline_ = {};
    }

    while (buffer_.size() <= read_cursor_) {
        co_await read_more();
    }

    const auto remaining_body = content_length - delivered_bytes_;
    const auto available = buffer_.size() - read_cursor_;
    const auto chunk_bytes = std::min(available, remaining_body);
    auto chunk = std::string_view(buffer_.data() + read_cursor_, chunk_bytes);
    read_cursor_ += chunk_bytes;
    delivered_bytes_ += chunk_bytes;
    if (delivered_bytes_ == content_length) {
        mark_finished();
    }

    co_return ::ruvia::as_bytes(chunk);
}

template <typename stream_type>
task<std::optional<std::span<const std::byte>>> stream_body_reader<stream_type>::read_chunked() {
    if (state_ == state_type::finished) {
        co_return std::nullopt;
    }
    const auto scratch = body_plan_.framing().transfer_codings().empty() ? std::span<char>{} : transfer_output();

    for (;;) {
        const auto source_value = !initial_body_and_pipeline_.empty() ? std::string_view(initial_body_and_pipeline_) : buffer_.view();
        const auto result_value = body_decoder_.decode(source_value.substr(read_cursor_), scratch);
        // Advancing the cursor keeps the returned chunk view intact; the bytes
        // behind it are reclaimed only by read_more(). Coded bytes stay
        // unconsumed until the transfer decoder takes them, so read_more()
        // never compacts decoder input across application reads.
        read_cursor_ += result_value.consumed_bytes();
        if (const auto* output = result_value.template get_if<decode_output>()) {
            co_return ::ruvia::as_bytes(output->bytes());
        }
        if (const auto* trailers = result_value.template get_if<http1_body_trailers>()) {
            if (trailers_.append_received(trailers->fields()).has_value()) {
                throw std::logic_error("HTTP/1 decoder published invalid request trailers");
            }
            continue;
        }
        if (result_value.template holds<decode_complete>()) {
            co_return std::nullopt;
        }
        if (const auto* failure = result_value.template get_if<http1_body_decode_failure>()) {
            throw make_http_protocol_error(failure->error());
        }
        materialize_initial_remainder(http_body_buffer_bytes);
        co_await read_more();
    }
}

template <typename stream_type>
std::span<char> stream_body_reader<stream_type>::transfer_output() {
    if (transfer_output_.empty()) {
        inbound_resize(transfer_output_, transfer_output_reservation_, http_body_buffer_bytes);
    }
    return std::span<char>(transfer_output_);
}

template <typename stream_type>
bool stream_body_reader<stream_type>::chunked() const noexcept {
    return body_plan_.framing().kind() == http1_framing_kind::chunked;
}

template <typename stream_type>
bool stream_body_reader<stream_type>::known_length() const noexcept {
    return body_plan_.framing().kind() == http1_framing_kind::known_length;
}

template <typename stream_type>
std::size_t stream_body_reader<stream_type>::declared_length() const noexcept {
    return static_cast<std::size_t>(body_plan_.framing().content_length());
}

template <typename stream_type>
bool stream_body_reader<stream_type>::exceeds_limit(std::size_t bytes_value) const noexcept {
    return body_limit_.exceeds(bytes_value);
}

template <typename stream_type>
void stream_body_reader<stream_type>::mark_finished() {
    state_ = state_type::finished;
    scanner_entry_.set_phase(connection_scanner::phase::idle);
    if (const auto observer = std::exchange(completion_observer_, nullptr)) {
        observer(completion_target_);
    }
}

template <typename stream_type>
lazy_buffered_body<stream_type>::lazy_buffered_body(stream_type& stream, inbound_buffer_account* inbound_buffers, std::string_view initial_body_and_pipeline, http1_request_body_plan body_plan, protocol_byte_limit body_limit_value, connection_scanner::entry& scanner_entry, http_interim_response_output& interim_output, const worker_ref& worker) :
    reader_(stream, inbound_buffers, initial_body_and_pipeline, body_plan, body_limit_value, scanner_entry, interim_output, worker),
    body_reservation_(inbound_buffers) {}

template <typename stream_type>
task<std::string_view> lazy_buffered_body<stream_type>::read_all(operation_options operation) {
    return reader_.read_all(body_, body_reservation_, std::move(operation));
}

template <typename stream_type>
task<void> lazy_buffered_body<stream_type>::discard(operation_options operation) {
    const operation_steps steps(std::move(operation));
    while (co_await reader_.read(steps.next("request body read"))) {
    }
}

template <typename stream_type>
http1_peer_eof_monitor<stream_type>::http1_peer_eof_monitor(stream_type& stream, const worker_ref& worker, stop_source& request_stop, bool request_pipelined, std::size_t existing_pipeline_bytes) :
    stream_(stream),
    request_stop_(request_stop),
    tasks_(worker),
    allowance_(max_http_header_bytes - std::min(max_http_header_bytes, existing_pipeline_bytes)),
    pipelined_(request_pipelined || existing_pipeline_bytes != 0) {}

template <typename stream_type>
void http1_peer_eof_monitor<stream_type>::start() {
    tasks_.spawn(read_peer());
}

template <typename stream_type>
void http1_peer_eof_monitor<stream_type>::ensure_writable() const {
    if (failure_ != nullptr) {
        std::rethrow_exception(failure_);
    }
    if (peer_aborted_) {
        throw inbound_transport_error(asio::error::operation_aborted, "HTTP response stream peer has disconnected");
    }
}

template <typename stream_type>
void http1_peer_eof_monitor<stream_type>::write_failed(const std::error_code& error) noexcept {
    peer_aborted_ = peer_aborted_ || is_inbound_connection_end(error);
    cancel();
}

template <typename stream_type>
void http1_peer_eof_monitor<stream_type>::cancel() noexcept {
    // Set before emitting: an already-queued successful completion must
    // retain its bytes but must not schedule another read after teardown.
    closing_ = true;
    cancellation_.emit(asio::cancellation_type::terminal);
}

template <typename stream_type>
task<void> http1_peer_eof_monitor<stream_type>::join() {
    if (!joined_) {
        joined_ = true;
        co_await tasks_.join();
    }
    if (failure_ != nullptr) {
        std::rethrow_exception(failure_);
    }
}

template <typename stream_type>
task<void> http1_peer_eof_monitor<stream_type>::read_peer() {
    try {
        // Stop once this bounded look-ahead is full. No input is discarded;
        // a reset behind that many pipelined bytes then surfaces only once
        // the handler finishes and the session consumes those requests.
        while (!closing_ && input_.size() < allowance_) {
            // A quiet SSE needs no look-ahead allocation. After the first
            // application byte, grow like the connection read buffer
            // instead of reserving the full 64 KiB header allowance.
            char first_byte;
            const bool first_read = input_.capacity() == 0;
            if (!first_read && input_.size() == input_.capacity()) {
                input_.reserve(std::min(allowance_, std::max(initial_read_buffer_bytes, input_.capacity() * 2)));
            }
            const auto space = first_read ? std::span<char>(&first_byte, 1) : input_.prepare_spare();
            // Cancel this operation, not the socket's concurrent writer.
            // Asio's SSL io_op feeds received encrypted input into its
            // engine before honoring read cancellation; it remains there
            // for the session's next read after this task has joined.
            const auto completion = co_await async_asio<std::size_t>([this, space](auto handler) mutable {
                stream_.async_read_some(asio::buffer(space), asio::bind_cancellation_slot(cancellation_.slot(), std::move(handler)));
            });
            // A terminal cancellation can race a successful read. Preserve
            // every returned byte before inspecting the shutdown state.
            if (first_read) {
                if (completion.value() != 0) {
                    input_.reserve(std::min(initial_read_buffer_bytes, allowance_));
                    input_.append(std::string_view(&first_byte, completion.value()));
                }
            } else {
                input_.commit(completion.value());
            }
            const auto error = completion.code();
            if (error) {
                if (closing_ && error == asio::error::operation_aborted) {
                    co_return;
                }
                if (is_inbound_connection_end(error)) {
                    // RFC 9112 section 9.6: within a pipeline -- this request
                    // arrived behind another, or more follow it -- a clean
                    // end (TCP FIN, TLS close_notify) closes only the request
                    // direction; every request received gets its response.
                    // That no longer depends on when the FIN arrives. A
                    // request that arrived alone, a reset, and a TLS stream
                    // truncated without close_notify end the response.
                    if (error == asio::error::eof && (pipelined_ || input_.size() != 0)) {
                        request_input_ended_ = true;
                        co_return;
                    }
                    peer_aborted_ = true;
                    request_stop_.request_stop();
                    co_return;
                }
                throw inbound_transport_error(error, "failed to monitor HTTP response stream peer");
            }
        }
    } catch (...) {
        failure_ = std::current_exception();
        request_stop_.request_stop();
    }
}

template class stream_body_reader<inbound_socket_stream>;
template class stream_body_reader<server_tls_stream>;
template class lazy_buffered_body<inbound_socket_stream>;
template class lazy_buffered_body<server_tls_stream>;
template class http1_peer_eof_monitor<inbound_socket_stream>;
template class http1_peer_eof_monitor<server_tls_stream>;

}  // namespace ruvia::detail
