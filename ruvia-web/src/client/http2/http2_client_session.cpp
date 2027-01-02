#include "client/http2/http2_client_session.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "client/exchange/http_client_deadlines.h"
#include "client/http2/http2_client_stream.h"
#include "client/pool/http_client_connection.h"
#include "client/response/http_client_response_state.h"
#include "context/inline_storage.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport/tcp/client_tcp_transport.h"

#ifdef RUVIA_ENABLE_HTTP2
namespace ruvia::detail {
namespace {

[[nodiscard]] client_transport_result http2_client_protocol_failure() noexcept {
    return {.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::protocol_error)};
}

constexpr std::chrono::milliseconds http2_client_close_flush_time{1000};

}  // namespace

bool http2_stream_write_stopped(const http2_client_stream& stream, const http_client_output_queue* output) noexcept {
    return stream.failed() || stream.retry_ || (output != nullptr && output->stopped_);
}

http2_client_session::http2_client_session(http_client_connection& handler, client_tcp_transport& transport, task_group& tasks, const worker_ref& worker_value, std::optional<timeout_duration> ping_interval) :
    handler_(handler),
    transport_(transport),
    tasks_(tasks),
    worker_(worker_value),
    ping_interval_(ping_interval),
    read_buffer_(),
    write_buffer_(),
    write_signal_(worker_value),
    state_signal_(worker_value),
    capacity_signal_(worker_value) {}

task<http2_client_session_start_result> http2_client_session::start(http2_client_options options, const operation_deadline& timeout) {
    if (session_tasks_ != 0) {
        std::terminate();
    }
    connection_.emplace(::ruvia::http2_connection::client(options));
    next_nonzero_id(generation_);
    failed_ = false;
    draining_ = false;
    closing_ = false;
    request_capacity_ = 0;
    read_buffer_.clear();
    const auto input = read_buffer_.prepare(read_buffer_bytes);
    for (;;) {
        while (connection_->wants_write()) {
            drain_output_batch(write_buffer_);
            const auto written = co_await transport_.write(write_buffer_, timeout);
            http_clear_string_retaining_small(write_buffer_, write_batch_bytes);
            if (!written.ok()) {
                reset();
                co_return http2_client_session_start_result{.status_ = http2_client_session_start_status::transport_failed, .transport_ = written};
            }
        }
        if (connection_->peer_settings().has_value()) {
            break;
        }
        const auto read = co_await transport_.read_some(input, timeout);
        if (!read.ok()) {
            reset();
            co_return http2_client_session_start_result{.status_ = http2_client_session_start_status::transport_failed, .transport_ = read};
        }
        if (!feed(std::string_view(input.data(), read.bytes_))) {
            reset();
            co_return http2_client_session_start_result{.status_ = http2_client_session_start_status::protocol_failed};
        }
    }
    const auto generation = generation_;
    const auto spawn = [this](task<void> operation) {
        ++session_tasks_;
        try {
            tasks_.spawn(std::move(operation));
        } catch (...) {
            --session_tasks_;
            throw;
        }
    };
    try {
        // spawn() runs inline. A buffered frame can fail the reader before
        // the first request has a stream to receive the session failure.
        spawn(run_reader(generation));
        if (!failed_) {
            spawn(run_writer(generation));
        }
        if (failed_) {
            if (close_failure_) {
                std::rethrow_exception(close_failure_);
            }
            co_return http2_client_session_start_result{.status_ = http2_client_session_start_status::transport_failed, .transport_ = close_result_};
        }
        if (ping_interval_) {
            last_input_ = std::chrono::steady_clock::now();
            ping_pending_ = false;
            schedule_ping(generation, deadline_after(last_input_, ping_interval_->value()));
        }
    } catch (...) {
        const auto failure = std::current_exception();
        fail(generation, {}, failure);
        std::rethrow_exception(failure);
    }
    co_return http2_client_session_start_result{};
}

::ruvia::http2_connection& http2_client_session::connection() noexcept {
    return *connection_;
}

bool http2_client_session::has_connection() const noexcept {
    return connection_.has_value();
}

bool http2_client_session::usable() const noexcept {
    return connection_.has_value() && session_tasks_ != 0 && !failed_ && !draining_;
}

std::size_t http2_client_session::available_request_streams(std::size_t local_limit) const noexcept {
    return usable() ? connection_->available_request_streams(local_limit) : 0;
}

bool http2_client_session::running() const noexcept {
    return session_tasks_ != 0;
}

bool http2_client_session::failed() const noexcept {
    return failed_;
}

bool http2_client_session::draining() const noexcept {
    return draining_;
}

bool http2_client_session::writing() const noexcept {
    return writing_;
}

bool http2_client_session::closing() const noexcept {
    return closing_ && !failed_;
}

std::uint64_t http2_client_session::generation() const noexcept {
    return generation_;
}

std::uint64_t http2_client_session::input_reads() const noexcept {
    return input_reads_;
}

void http2_client_session::mark_draining() noexcept {
    const bool was_usable = usable();
    draining_ = true;
    if (was_usable) {
        handler_.on_http2_draining();
    }
    state_signal_.notify();
    capacity_signal_.notify();
}

void http2_client_session::wake_writer() noexcept {
    if (connection_.has_value() && !failed_ && connection_->wants_write()) {
        write_signal_.notify();
    }
}

worker_signal& http2_client_session::state_signal() noexcept {
    return state_signal_;
}

worker_signal& http2_client_session::capacity_signal() noexcept {
    return capacity_signal_;
}

void http2_client_session::fail(const client_transport_result& transport, std::exception_ptr failure) noexcept {
    fail(generation_, transport, std::move(failure));
}

bool http2_client_session::begin_close(const client_transport_result& transport) noexcept {
    if (closing()) {
        return true;
    }
    if (!connection_.has_value() || session_tasks_ == 0 || failed_) {
        fail(transport);
        return false;
    }
    const auto generation = generation_;
    close_result_ = transport;
    try {
        if (transport.status_ != client_transport_status::eof) {
            (void)connection_->begin_drain();
        }
        if (!close_timer_.schedule(worker_, deadline_after(http2_client_close_flush_time), [this, generation](worker_timer_status) noexcept {
            fail(generation, close_result_, {});
        })) {
            fail(generation, transport, {});
            return false;
        }
    } catch (...) {
        fail(generation, transport, {});
        return false;
    }
    closing_ = true;
    mark_draining();
    write_signal_.notify();
    return true;
}

void http2_client_session::submit_reset(http_stream_id stream_id, http2_error_code error) noexcept {
    if (stream_id == 0 || !connection_.has_value() || failed_) {
        return;
    }
    try {
        if (connection_->submit_reset(stream_id, error) == http_submit_status::accepted && connection_->wants_write()) {
            write_signal_.notify();
        }
    } catch (...) {
        fail({}, std::current_exception());
    }
}

http_finish_status http2_client_session::submit_request_finish(http_stream_id stream_id, const http_header_block& trailers) {
    if (trailers.empty()) {
        return connection_->finish_request(stream_id);
    }
    const inline_http_header_views views(trailers);
    return connection_->finish_request(stream_id, views.view());
}

std::size_t http2_client_session::output_end_offset() const noexcept {
    return written_bytes_ + write_buffer_.size() + http_multiplex_progress_access::pending_output_bytes(*connection_);
}

bool http2_client_session::output_flushed(std::size_t end_offset) const noexcept {
    // The live output queue spans less than half the counter range, so
    // unsigned distance also orders a batch crossing counter wrap.
    return written_bytes_ - end_offset <= (std::numeric_limits<std::size_t>::max)() / 2;
}

task<void> http2_client_session::wait_output_flushed(const http2_client_stream& stream, const http_client_output_queue* output) {
    return wait_output_flushed(generation_, stream, output);
}

task<void> http2_client_session::wait_output_flushed(std::uint64_t generation, const http2_client_stream& stream, const http_client_output_queue* output) {
    // Capture this submission's place in the FIFO. Later frames from
    // siblings must not extend a completed write's inactivity deadline.
    const auto end_offset = output_end_offset();
    while (!ended(generation) && !output_flushed(end_offset) && !http2_stream_write_stopped(stream, output)) {
        co_await state_signal_.wait();
    }
}

bool http2_client_session::should_wait_for_send_window(std::uint64_t generation, const http2_client_stream& stream, const http_client_output_queue* output) const noexcept {
    if (ended(generation) || http2_stream_write_stopped(stream, output)) {
        return false;
    }
    const auto window = connection_->send_window_state(*stream.id_);
    return window && window->available_ == 0 && !connection_->stream_aborted(*stream.id_);
}

task<http2_client_data_status> http2_client_session::send_data(http2_client_stream& stream, std::string_view bytes, http_stream_end end_stream, std::size_t chunk_bytes, const http_client_output_queue* output) {
    const auto generation = generation_;
    const auto stream_id = *stream.id_;
    bool end_pending = http_stream_ends(end_stream);
    while (!bytes.empty() || end_pending) {
        if (ended(generation) || http2_stream_write_stopped(stream, output)) {
            co_return http2_client_data_status::stopped;
        }
        if (connection_->stream_aborted(stream_id)) {
            co_return http2_client_data_status::rejected;
        }
        http_data_submit_result submitted{};
        try {
            submitted = connection_->submit_data(stream_id, bytes, end_stream, chunk_bytes);
        } catch (const std::logic_error&) {
            co_return http2_client_data_status::rejected;
        }
        bytes.remove_prefix(submitted.consumed_bytes_);
        if (submitted.status_ == http_data_submit_status::complete) {
            if (end_pending && stream.response_.accepted_tunnel()) {
                stream.tunnel_end_offset_ = output_end_offset();
            }
            end_pending = false;
        }
        wake_writer();
        if (submitted.status_ == http_data_submit_status::closed || submitted.status_ == http_data_submit_status::invalid_message) {
            co_return http2_client_data_status::rejected;
        }
        if (submitted.status_ == http_data_submit_status::expectation_pending) {
            co_await state_signal_.wait();
            continue;
        }
        co_await wait_output_flushed(generation, stream, output);
        if (submitted.consumed_bytes_ != 0 && !ended(generation) && !http2_stream_write_stopped(stream, output)) {
            stream.write_progress();
        }
        if (submitted.status_ == http_data_submit_status::backpressured) {
            while (should_wait_for_send_window(generation, stream, output)) {
                co_await state_signal_.wait();
            }
        }
    }
    co_return http2_client_data_status::submitted;
}

task<http2_client_data_status> http2_client_session::finish_request(const http2_client_stream& stream, const http_header_block& trailers, const http_client_output_queue* output) {
    const auto generation = generation_;
    const auto stream_id = *stream.id_;
    for (;;) {
        if (ended(generation) || http2_stream_write_stopped(stream, output)) {
            co_return http2_client_data_status::stopped;
        }
        if (connection_->stream_aborted(stream_id)) {
            co_return http2_client_data_status::rejected;
        }
        http_finish_status finished{};
        try {
            finished = submit_request_finish(stream_id, trailers);
        } catch (const std::logic_error&) {
            co_return http2_client_data_status::rejected;
        }
        wake_writer();
        if (finished == http_finish_status::accepted) {
            co_await wait_output_flushed(generation, stream, output);
            co_return http2_client_data_status::submitted;
        }
        if (finished != http_finish_status::backpressured) {
            co_return http2_client_data_status::rejected;
        }
        while (should_wait_for_send_window(generation, stream, output)) {
            co_await state_signal_.wait();
        }
    }
}

void http2_client_session::reset() noexcept {
    if (session_tasks_ == 0) {
        connection_.reset();
        close_failure_ = nullptr;
        read_buffer_.clear();
        std::string().swap(write_buffer_);
    }
}

bool http2_client_session::ended(std::uint64_t generation) const noexcept {
    return generation != generation_ || failed_ || !connection_.has_value();
}

void http2_client_session::schedule_ping(std::uint64_t generation, std::chrono::steady_clock::time_point deadline) {
    if (!ping_timer_.schedule(worker_, deadline, [this, generation](worker_timer_status outcome) noexcept {
        if (outcome == worker_timer_status::expired) {
            check_liveness(generation);
        } else {
            fail(generation, {.status_ = client_transport_status::aborted, .abort_ = client_abort_reason::closing}, {});
        }
    })) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/2 ping timer stopped");
    }
}

void http2_client_session::check_liveness(std::uint64_t generation) noexcept {
    if (ended(generation) || session_tasks_ == 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto interval = ping_interval_->value();
    try {
        if (ping_pending_ && last_input_ > ping_sent_at_) {
            ping_pending_ = false;
        }
        if (ping_pending_) {
            if (now >= deadline_after(ping_sent_at_, interval)) {
                fail(generation, {.status_ = client_transport_status::aborted, .abort_ = client_abort_reason::timeout}, {});
            } else {
                schedule_ping(generation, deadline_after(ping_sent_at_, interval));
            }
            return;
        }
        if (const auto idle_deadline = deadline_after(last_input_, interval); idle_deadline > now) {
            schedule_ping(generation, idle_deadline);
            return;
        }
        if (connection_->submit_ping() != http_submit_status::accepted) {
            return;
        }
        ping_pending_ = true;
        ping_sent_at_ = now;
        wake_writer();
        schedule_ping(generation, deadline_after(now, interval));
    } catch (...) {
        fail(generation, {}, std::current_exception());
    }
}

void http2_client_session::drain_output_batch(std::string& output) {
    output.clear();
    (void)connection_->drain_output_batch(write_batch_bytes, output);
}

bool http2_client_session::feed(std::string_view bytes_value) {
    for (;;) {
        const auto status = connection_->feed(bytes_value);
        drain();
        if (status == http2_feed_status::protocol_failure || connection_->connection_error()) {
            return false;
        }
        if (status != http2_feed_status::events_pending) {
            return true;
        }
    }
}

void http2_client_session::publish_state() noexcept {
    state_signal_.notify();
    const auto capacity = usable() ? connection_->available_request_streams((std::numeric_limits<std::size_t>::max)()) : 0;
    if (capacity > request_capacity_) {
        capacity_signal_.notify();
        handler_.on_http2_capacity();
    }
    request_capacity_ = capacity;
}

void http2_client_session::finish_task(std::uint64_t generation) noexcept {
    if (generation != generation_ || session_tasks_ == 0) {
        std::terminate();
    }
    --session_tasks_;
    state_signal_.notify();
    if (session_tasks_ == 0) {
        handler_.on_http2_stopped();
    }
}

http2_client_session::task_guard::~task_guard() {
    session_.finish_task(generation_);
}

task<void> http2_client_session::run_reader(std::uint64_t generation) {
    const task_guard guard{*this, generation};
    const auto input = read_buffer_.prepare(read_buffer_bytes);
    const operation_deadline unbounded(std::nullopt);
    try {
        while (generation_ == generation && !failed_) {
            const auto read = co_await transport_.read_some(input, unbounded);
            if (!read.ok()) {
                if (read.status_ == client_transport_status::eof && writing_ && !ended(generation)) {
                    // A tunnel FIN may still be completing locally. Let the
                    // writer settle it, but stop admission now: there can be
                    // no more responses, even with an unbounded write timeout.
                    (void)begin_close(read);
                } else {
                    fail(generation, read, {});
                }
                co_return;
            }
            if (generation_ != generation || failed_) {
                co_return;
            }
            ++input_reads_;
            if (ping_interval_) {
                last_input_ = std::chrono::steady_clock::now();
            }
            if (!feed(std::string_view(input.data(), read.bytes_))) {
                fail(generation, http2_client_protocol_failure(), {});
                co_return;
            }
        }
    } catch (...) {
        fail(generation, {}, std::current_exception());
    }
}

task<void> http2_client_session::run_writer(std::uint64_t generation) {
    const task_guard guard{*this, generation};
    try {
        for (;;) {
            while (generation_ == generation && !failed_ && connection_->wants_write()) {
                drain_output_batch(write_buffer_);
                writing_ = true;
                const auto written = co_await transport_.write(write_buffer_, operation_deadline(handler_.http2_write_timeout()));
                writing_ = false;
                if (written.ok()) {
                    written_bytes_ += write_buffer_.size();
                }
                http_clear_string_retaining_small(write_buffer_, write_batch_bytes);
                if (!written.ok()) {
                    fail(generation, written, {});
                    co_return;
                }
                publish_state();
            }
            if (generation_ != generation || failed_) {
                co_return;
            }
            if (closing_) {
                fail(generation, close_result_, {});
                co_return;
            }
            co_await write_signal_.wait();
        }
    } catch (...) {
        writing_ = false;
        fail(generation, {}, std::current_exception());
    }
}

void http2_client_session::drain() {
    while (auto event = connection_->next_event()) {
        handler_.on_http2_event(*event);
    }
    if (connection_->wants_write()) {
        write_signal_.notify();
    }
    publish_state();
}

void http2_client_session::fail(std::uint64_t generation, const client_transport_result& transport, std::exception_ptr failure) noexcept {
    if (generation != generation_ || failed_) {
        return;
    }
    failed_ = true;
    draining_ = true;
    close_result_ = transport;
    close_failure_ = std::move(failure);
    ping_timer_.cancel();
    close_timer_.cancel();
    transport_.close();
    handler_.on_http2_failure(close_result_, close_failure_);
    write_signal_.notify();
    state_signal_.notify();
    capacity_signal_.notify();
}

}  // namespace ruvia::detail
#endif
