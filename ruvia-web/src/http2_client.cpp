#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <tl/expected.hpp>

#include "http2_client_session.h"
#include "http_client_connection.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "http_client_multiplexed.h"
#include "http_client_pool.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "inline_storage.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_HTTP2
namespace ruvia::detail {
namespace {

[[nodiscard]] client_transport_result http2_client_protocol_failure() noexcept {
    return {.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::protocol_error)};
}

constexpr std::chrono::milliseconds http2_client_goaway_flush_time{1000};

[[nodiscard]] bool http2_stream_write_stopped(const http2_client_stream& stream, const http_client_output_queue* output) noexcept {
    return stream.failed() || stream.retry_ || (output != nullptr && output->stopped_);
}

}  // namespace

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
    try {
        ++session_tasks_;
        try {
            tasks_.spawn(run_reader(generation));
        } catch (...) {
            --session_tasks_;
            throw;
        }
        ++session_tasks_;
        try {
            tasks_.spawn(run_writer(generation));
        } catch (...) {
            --session_tasks_;
            throw;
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
        (void)connection_->begin_drain();
        if (!close_timer_.schedule(worker_, deadline_after(http2_client_goaway_flush_time), [this, generation](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                fail(generation, close_result_, {});
            }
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

bool http2_client_session::output_flushed() const noexcept {
    return !writing_ && connection_.has_value() && !connection_->wants_write();
}

task<void> http2_client_session::wait_output_flushed(const http2_client_stream& stream, const http_client_output_queue* output) {
    return wait_output_flushed(generation_, stream, output);
}

task<void> http2_client_session::wait_output_flushed(std::uint64_t generation, const http2_client_stream& stream, const http_client_output_queue* output) {
    while (!ended(generation) && (connection_->wants_write() || writing_) && !http2_stream_write_stopped(stream, output)) {
        co_await state_signal_.wait();
    }
}

bool http2_client_session::should_wait_for_send_window(std::uint64_t generation, const http2_client_stream& stream, const http_client_output_queue* output) const noexcept {
    if (ended(generation) || http2_stream_write_stopped(stream, output)) {
        return false;
    }
    const auto window = connection_->send_window_state(stream.stream_id_);
    return window && window->available_ == 0 && !connection_->stream_aborted(stream.stream_id_);
}

task<http2_client_data_status> http2_client_session::send_data(const http2_client_stream& stream, std::string_view bytes, http_stream_end end_stream, std::size_t chunk_bytes, const http_client_output_queue* output, bool* end_submitted) {
    const auto generation = generation_;
    const auto stream_id = stream.stream_id_;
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
            if (end_pending && end_submitted != nullptr) {
                *end_submitted = true;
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
    const auto stream_id = stream.stream_id_;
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
        read_buffer_.clear();
        std::string().swap(write_buffer_);
    }
}

bool http2_client_session::ended(std::uint64_t generation) const noexcept {
    return generation != generation_ || failed_ || !connection_.has_value();
}

void http2_client_session::schedule_ping(std::uint64_t generation, std::chrono::steady_clock::time_point deadline) {
    (void)ping_timer_.schedule(worker_, deadline, [this, generation](worker_timer_status outcome) noexcept {
        if (outcome == worker_timer_status::expired) {
            check_liveness(generation);
        }
    });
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
                if (read.status_ == client_transport_status::eof) {
                    while (generation_ == generation && writing_ && !failed_) {
                        co_await state_signal_.wait();
                    }
                    if (generation_ != generation || failed_) {
                        co_return;
                    }
                }
                fail(generation, read, {});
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
    ping_timer_.cancel();
    close_timer_.cancel();
    transport_.close();
    handler_.on_http2_failure(transport, std::move(failure));
    write_signal_.notify();
    state_signal_.notify();
    capacity_signal_.notify();
}

std::optional<timeout_duration> http_client_connection::http2_write_timeout() const noexcept {
    if (http2_streams_.empty()) {
        return pool_.config().write_timeout_;
    }
    std::optional<timeout_duration> maximum;
    for (const auto* stream : http2_streams_) {
        const auto bound = stream->deadlines_.timeouts().write_;
        if (!bound) {
            return std::nullopt;
        }
        if (!maximum || maximum->value() < bound->value()) {
            maximum = bound;
        }
    }
    return maximum;
}

void http_client_connection::restart_http2_stream_read(http2_client_stream& stream) {
    if (stream.complete_) {
        stream.deadlines_.on_receive_complete();
    } else {
        stream.deadlines_.on_read_progress(stream.state_->read_inactivity_suppressed());
    }
    schedule_http2_stream_timer(stream);
}

void http_client_connection::schedule_http2_stream_timer(http2_client_stream& stream) {
    stream.timer_.schedule_with_retry(
        pool_.worker(),
        stream.deadlines_,
        &stream,
        +[](void* target) noexcept {
        auto& target_stream = *static_cast<http2_client_stream*>(target);
        target_stream.connection_.cancel_http2_stream(target_stream, client_abort_reason::timeout);
    },
        +[](void* target, std::exception_ptr failure) noexcept {
        auto& target_stream = *static_cast<http2_client_stream*>(target);
        target_stream.connection_.fail_http2_stream(target_stream, std::move(failure), true);
    });
}

void http_client_connection::arm_http2_write_timer(worker_timer_registration& write_timer, http2_client_stream& stream) {
    if (const auto deadline = stream.deadlines_.single_write_deadline().deadline()) {
        (void)write_timer.schedule(pool_.worker(), *deadline, [this, &stream](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                cancel_http2_stream(stream, client_abort_reason::timeout);
            }
        });
    }
}

std::uint64_t http_client_connection::next_http2_request_id() noexcept {
    return next_nonzero_id(next_http2_request_id_);
}

void http_client_connection::register_http2_stream(http2_client_stream& stream) {
    if (stream.stream_id_ != 0) {
        // A push already has an ID. Reserve its list slot before publishing
        // the borrow: the caller's registration guard is not armed yet.
        if (http2_streams_.size() == http2_streams_.capacity()) {
            http2_streams_.reserve((std::max)(std::size_t{1}, http2_streams_.size() * 2));
        }
        stream.deadlines_.begin_exchange(true);
    }
    schedule_http2_stream_timer(stream);
    if (stream.stream_id_ != 0) {
        (void)http2_active_streams_.try_emplace(stream.stream_id_, stream);
    }
    stream.registry_index_ = http2_streams_.size();
    http2_streams_.push_back(&stream);
    if (auto* ex = stream.state_->exchange_control()) {
        ex->http2_stream_ = &stream;
    }
    end_idle();
}

void http_client_connection::bind_http2_stream_id(http2_client_stream& stream, http_stream_id stream_id) {
    stream.stream_id_ = stream_id;
    (void)http2_active_streams_.try_emplace(stream_id, stream);
}

bool http_client_connection::http2_exchange_complete(const http2_client_stream& stream) noexcept {
    if (stream.state_->tunnel_receive_ended() && stream.state_->tunnel()->output_.ended_) {
        return true;
    }
    if (!stream.complete_) {
        return false;
    }
    if (const auto* output = stream.state_->output()) {
        return output->ended_ || output->stopped_;
    }
    return !stream.request_body_pending_;
}

void http_client_connection::fail_http2_stream(http2_client_stream& stream, std::exception_ptr failure, bool reset_stream) noexcept {
    if (http2_exchange_complete(stream) || stream.failed()) {
        return;
    }
    stream.failure_ = std::move(failure);
    stream.state_->request_informational_stop();
    if (reset_stream) {
        http2_.submit_reset(stream.stream_id_);
    }
    wake_http2_stream(stream);
}

void http_client_connection::wake_http2_stream(http2_client_stream& stream) noexcept {
    stream.signal_.notify();
    http2_.state_signal().notify();
    if (stream.stream_id_ == 0) {
        http2_.capacity_signal().notify();
    }
}

void http_client_connection::release_response_data(http_client_response_state& state_value) noexcept {
    if (!state_value.release_data_credit()) {
        return;
    }
    http2_.wake_writer();
    const auto* ex = state_value.exchange_control();
    if (auto* stream = ex != nullptr ? ex->http2_stream_ : nullptr; stream != nullptr && stream->state_ == &state_value) {
        try {
            restart_http2_stream_read(*stream);
        } catch (...) {
            fail_http2_stream(*stream, std::current_exception(), true);
        }
    }
}

void http_client_connection::publish_http2_head(http2_client_stream& stream, http_stream_response_head_event& event) {
    auto& state_value = *stream.state_;
    const auto request_content_signal = event.request_content_signal();
    const bool stream_ended = event.stream_ended();
    const auto received_status = event.head().received_status();
    const auto protocol_version = event.head().protocol_version();
    retain_http_client_binary_response_head(state_value, std::move(event).take_head());
    if (auto* websocket = stream.websocket_) {
        accept_extended_connect_websocket_response(*websocket, received_status.status(), state_value.headers_, stream_ended, "invalid HTTP/2 WebSocket handshake response");
    }
    publish_http_client_final_head(
        state_value,
        pool_.policy(),
        {
            .status_ = received_status,
            .protocol_version_ = protocol_version,
            .request_content_signal_ = request_content_signal,
            .origin_target_ = stream.addresses_origin_ ? std::optional(stream.request_target_) : std::nullopt,
            .opens_tunnel_ = state_value.tunnel() != nullptr && received_status.status().is_successful(),
        });
    stream.deadlines_.on_final_head(state_value.accepted_tunnel() != nullptr, state_value.read_inactivity_suppressed());
    stream.signal_.notify();
    schedule_http2_stream_timer(stream);
}

void http_client_connection::consume_http2_data(http_stream_data_event& event) {
    const auto stream_id = event.stream_id();
    auto credit = std::move(event).take_credit();
    auto* stream = http2_active_streams_.find(stream_id);
    if (stream == nullptr || stream->complete_ || stream->failed()) {
        return;
    }
    try {
        switch (receive_multiplexed_client_data(*stream->state_, stream->deadlines_, event, std::move(credit), pool_.config().max_response_bytes_)) {
            case http_client_data_receive_status::too_large:
                stream->error_ = make_error_code(http_client_errc::response_too_large);
                stream->state_->request_informational_stop();
                http2_.submit_reset(stream_id);
                wake_http2_stream(*stream);
                break;
            case http_client_data_receive_status::progress:
                restart_http2_stream_read(*stream);
                break;
            case http_client_data_receive_status::waiting_for_credit:
                schedule_http2_stream_timer(*stream);
                break;
        }
    } catch (...) {
        fail_http2_stream(*stream, std::current_exception(), true);
    }
}

void http_client_connection::finish_http2_message(http_stream_id stream_id, http_stream_message_end_event& end) {
    auto* stream = http2_active_streams_.find(stream_id);
    if (stream == nullptr || stream->failed()) {
        return;
    }
    try {
        auto& state_value = *stream->state_;
        finish_multiplexed_client_body(state_value, stream->deadlines_, end);
        stream->complete_ = true;
        schedule_http2_stream_timer(*stream);
        state_value.body_signal_.notify();
        stream->signal_.notify();
    } catch (...) {
        fail_http2_stream(*stream, std::current_exception(), false);
    }
}

void http_client_connection::on_http2_event(http2_event& event) {
    if (auto* origins = event.origin_advertisement()) {
        pool_.advertisements().retain(index_, http_protocol_version::http2, std::move(*origins));
    } else if (const auto* service = event.alternative_service_advertisement()) {
        pool_.advertisements().retain(index_, *service);
        if (service->stream_id_ != 0) {
            if (auto* stream = http2_active_streams_.find(service->stream_id_); stream != nullptr && stream->addresses_origin_ && stream->state_ != nullptr) {
                if (const auto* ex = stream->state_->exchange_control(); ex != nullptr && ex->route_ != nullptr) {
                    const http_header_view field("alt-svc", service->field_value_);
                    pool_.observe_alt_svc(*ex->route_, std::span<const http_header_view>(&field, 1));
                }
            }
        } else if (alias_route() && service->origin_.size() > 8 && http_ascii_equals_ignore_case(std::string_view(service->origin_).substr(0, 8), "https://") && http_authorities_equal(borrowed_text(std::string_view(service->origin_).substr(8)), borrowed_text(std::string_view(pool_.config().authority_)), 443)) {
            const http_header_view field("alt-svc", service->field_value_);
            pool_.observe_alt_svc(http_client_route{.origin_ = pool_.config().origin(), .authority_ = pool_.config().authority_, .dial_host_ = pool_.config().dial_host_, .dial_port_ = pool_.config().dial_port_, .server_name_ = pool_.config().tls_.tls_host(pool_.config().host_), .alias_origin_ = true, .alias_transport_ = true, .versions_ = pool_.config().versions_}, std::span<const http_header_view>(&field, 1));
        }
    }
    if (auto* push = event.push_promise()) {
        pool_.accept_http2_push(*this, std::move(*push));
    } else if (auto* interim = event.informational_head()) {
        auto* stream = http2_active_streams_.find(interim->stream_id());
        if (stream == nullptr || stream->complete_ || stream->failed()) {
            return;
        }
        try {
            const auto content_signal = interim->request_content_signal();
            auto& state_value = *stream->state_;
            state_value.retain_informational(std::move(*interim).take_head(), content_signal);
            queue_multiplexed_client_informational(
                pool_.tasks(),
                state_value,
                stream->deadlines_,
                stream->deadlines_.active_deadline(),
                borrowed_operations_,
                multiplexed_client_informational_callbacks{
                    .owner_ = this,
                    .stream_id_ = stream->stream_id_,
                    .release_ = +[](void* owner) noexcept {
                auto& self = *static_cast<http_client_connection*>(owner);
                if (--self.borrowed_operations_ == 0) {
                    self.pool_.connection_retired();
                }
            },
                    .settle_ = +[](void* owner, http_stream_id stream_id, http_client_response_state& response, std::exception_ptr& failure) noexcept {
                auto& self = *static_cast<http_client_connection*>(owner);
                auto* current = self.http2_active_streams_.find(stream_id);
                if (current == nullptr || current->state_ != &response) {
                    failure = {};
                    return;
                }
                if (current->failed()) {
                    failure = {};
                } else if (!failure && !current->retry_ && !response.data_credit_) {
                    try {
                        self.restart_http2_stream_read(*current);
                    } catch (...) {
                        failure = std::current_exception();
                    }
                }
                if (failure) {
                    current->failure_ = failure;
                    self.http2_.submit_reset(current->stream_id_);
                }
                self.wake_http2_stream(*current);
            },
                });
            if (!stream->failed()) {
                restart_http2_stream_read(*stream);
            }
        } catch (...) {
            fail_http2_stream(*stream, std::current_exception(), true);
        }
    } else if (auto* head = event.response_head()) {
        auto* stream = http2_active_streams_.find(head->stream_id());
        if (stream == nullptr || stream->complete_ || stream->failed()) {
            return;
        }
        try {
            publish_http2_head(*stream, *head);
        } catch (...) {
            fail_http2_stream(*stream, std::current_exception(), true);
        }
    } else if (auto* chunk = event.data()) {
        consume_http2_data(*chunk);
    } else if (const auto* tunnel_end = event.tunnel_end()) {
        if (auto* stream = http2_active_streams_.find(tunnel_end->stream_id()); stream != nullptr && !stream->failed()) {
            auto& state_value = *stream->state_;
            if (auto* tunnel = state_value.accepted_tunnel()) {
                tunnel->receive_ended_ = true;
                state_value.body_signal_.notify();
            } else {
                stream->error_ = make_error_code(http_client_errc::protocol_error);
            }
            stream->deadlines_.on_receive_complete();
            stream->signal_.notify();
        }
    } else if (auto* end = event.message_end()) {
        finish_http2_message(end->stream_id(), *end);
    } else if (const auto* closed = event.stream_closed()) {
        if (auto* stream = http2_active_streams_.find(closed->stream_id()); stream != nullptr && !stream->failed() && !stream->retry_) {
            auto& state_value = *stream->state_;
            const auto close_error = closed->try_http2_error().value_or(http2_error_code::internal_error);
            if (stream->complete_) {
                if (auto* output = state_value.output()) {
                    output->stop();
                }
                stream->signal_.notify();
            } else if (closed->source() == http_stream_close_source::peer && close_error == http2_error_code::http11_required && !state_value.head_ready_ && state_value.push() == nullptr) {
                stream->retry_ = true;
                stream->http11_required_ = true;
                if (alpn_ == client_alpn::negotiate) {
                    pool_.require_http11();
                    http2_.mark_draining();
                }
                stream->signal_.notify();
            } else if (stream->websocket_ && state_value.tunnel_receive_ended() && closed->source() == http_stream_close_source::peer && close_error == http2_error_code::no_error) {
                stream->complete_ = true;
                state_value.complete_ = true;
                auto& output = state_value.tunnel()->output_;
                output.ended_ = true;
                output.notify_chunk();
                output.space_.notify();
                state_value.body_signal_.notify();
                stream->signal_.notify();
            } else if (!state_value.tunnel_receive_ended() || !state_value.tunnel()->output_.end_requested_ || close_error != http2_error_code::no_error) {
                stream->error_ = make_error_code(http_client_errc::protocol_error);
                stream->signal_.notify();
            }
        }
    } else if (const auto* unprocessed = event.request_unprocessed()) {
        if (auto* stream = http2_active_streams_.find(unprocessed->stream_id()); stream != nullptr && !stream->complete_ && !stream->failed()) {
            stream->retry_ = true;
            stream->signal_.notify();
        }
    } else if (const auto* goaway = event.goaway()) {
        if (goaway->error() == http2_error_code::http11_required && alpn_ == client_alpn::negotiate) {
            pool_.require_http11();
        }
        http2_.mark_draining();
    }
}

void http_client_connection::on_http2_failure(const client_transport_result& transport, std::exception_ptr failure) noexcept {
    end_idle();
    connected_ = false;
    if (alpn_ != client_alpn::http2) {
        protocol_ = protocol_type::unknown;
    }
    auto stream_error = make_error_code(http_client_errc::io_error);
    if (const auto reason = transport_.abort_reason(); reason != client_abort_reason::none) {
        stream_error = http_client_abort_error(reason);
    } else if (transport.status_ == client_transport_status::aborted) {
        stream_error = http_client_abort_error(transport.abort_);
    } else if (transport.status_ != client_transport_status::ok) {
        stream_error = http_client_transport_error(transport);
    }
    for (auto* stream : http2_streams_) {
        stream->state_->request_informational_stop();
        if (transport.status_ == client_transport_status::eof && failure == nullptr && !stream->failed() && !stream->retry_ && stream->tunnel_end_submitted_ && http2_.output_flushed() && stream->state_->tunnel_receive_ended()) {
            stream->state_->tunnel()->output_.finish();
            stream->complete_ = true;
        }
        if (!http2_exchange_complete(*stream) && !stream->failed() && !stream->retry_) {
            if (failure != nullptr) {
                stream->failure_ = failure;
            } else {
                stream->error_ = stream_error;
            }
        }
        stream->signal_.notify();
    }
}

void http_client_connection::cancel_http2_stream(http2_client_stream& stream, client_abort_reason reason, http2_error_code error) noexcept {
    if (http2_exchange_complete(stream) || stream.failed() || stream.retry_) {
        return;
    }
    stream.error_ = http_client_abort_error(reason);
    stream.state_->request_informational_stop();
    if (reason == client_abort_reason::timeout && stream.stream_id_ != 0 && http2_.running() && http2_.input_reads() == stream.input_mark_) {
        http2_.fail({.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::timed_out)});
    } else {
        http2_.submit_reset(stream.stream_id_, error);
    }
    wake_http2_stream(stream);
}

void http_client_connection::remove_http2_stream(http2_client_stream& stream) noexcept {
    if (stream.state_->informational_active()) {
        stream.state_->request_informational_stop();
    }
    if (auto* ex = stream.state_->exchange_control(); ex != nullptr && ex->http2_stream_ == &stream) {
        ex->http2_stream_ = nullptr;
    }
    const auto* output = stream.state_->output();
    const bool both_halves_closed = stream.complete_ && !stream.failed() && (output ? output->ended_ : !stream.request_body_pending_);
    const bool response_kept = stream.complete_ && !stream.failed() && !stream.state_->abandoned_;
    if (!stream.retry_ && stream.stream_id_ != 0 && !both_halves_closed) {
        http2_.submit_reset(stream.stream_id_, response_kept ? http2_error_code::no_error : http2_error_code::cancel);
    }
    stream.timer_.cancel();
    if (stream.state_->release_data_credit()) {
        http2_.wake_writer();
    }
    if (stream.stream_id_ != 0) {
        (void)http2_active_streams_.erase(stream.stream_id_);
    }
    const auto index = stream.registry_index_;
    if (index >= http2_streams_.size() || http2_streams_[index] != &stream) {
        std::terminate();
    }
    auto* const back = http2_streams_.back();
    http2_streams_[index] = back;
    back->registry_index_ = index;
    http2_streams_.pop_back();
    http2_.state_signal().notify();
    if (http2_.draining() && http2_streams_.empty() && http2_.running()) {
        close_http2_session();
    } else if (http2_streams_.empty() && http2_.usable()) {
        begin_idle();
    }
}

void http_client_connection::reprioritize(http_client_response_state& state_value, http_priority priority) {
    const auto* ex = state_value.exchange_control();
    if (ex == nullptr || generation_ != ex->connection_generation_ || !http2_.has_connection() || !http2_.running() || http2_.failed()) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/2 response connection is retired");
    }
    const auto status = http2_.connection().submit_priority_update(ex->stream_id_, {.urgency_ = priority.urgency_, .incremental_ = priority.incremental_});
    if (status != http_submit_status::accepted) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/2 priority update rejected");
    }
    http2_.wake_writer();
}

task<void> http_client_connection::wait_for_http2_session_stop(const operation_deadline& timeout, stop_token stop_token_value, http_client_response_state& response) {
    worker_timer_registration deadline_timer;
    if (const auto deadline = timeout.deadline()) {
        if (*deadline <= std::chrono::steady_clock::now()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/2 session shutdown wait timed out");
        }
        (void)deadline_timer.schedule(pool_.worker(), *deadline, [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                http2_.state_signal().notify();
            }
        });
    }
    ++state_waiter_count_;
    struct waiter_count_guard final {
        std::size_t& count_;
        ~waiter_count_guard() {
            --count_;
        }
    } count_guard{state_waiter_count_};
    const auto notify_state = +[](void* target) noexcept {
        static_cast<http_client_connection*>(target)->http2_.state_signal().notify();
    };
    http_client_response_cancellation cancellation(pool_, response, this, notify_state);
    cancellation.arm(stop_token_value);
    while (http2_.running() || !http2_streams_.empty()) {
        if (stop_token_value.stop_requested() || response.abandoned_) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/2 session shutdown wait cancelled");
        }
        if (timeout.expired()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/2 session shutdown wait timed out");
        }
        co_await http2_.state_signal().wait();
    }
}

// Only a capacity wait outlives the submission stack. The exchange and
// policy own all field text except a merged Cookie, which must not be
// reselected from a potentially changed jar when the stream resumes.
struct http_client_connection::pending_http2_head final {
    pending_http2_head(const http_request_head_view& head, client_prepared_request_scratch&& scratch) :
        fields_(std::move(scratch.headers_).take_fields()),
        cookies_(std::move(scratch.cookies_).take_text()),
        head_(head) {
        if (!cookies_.empty()) {
            auto cookie = std::ranges::find(fields_, "cookie", &http_header_view::name);
            *cookie = http_header_view{"cookie", cookies_};
        }
        head_.headers_ = fields_;
    }
    pending_http2_head(const pending_http2_head&) = delete;
    pending_http2_head& operator=(const pending_http2_head&) = delete;

    std::vector<http_header_view> fields_;
    std::string cookies_;
    http_request_head_view head_;
};

bool http_client_connection::submit_http2_head(const http_client_request_storage& request, http2_client_stream& stream, const operation_deadline& acquire, std::optional<pending_http2_head>& pending) {
    const auto submit = [&](const http_request_head_view& head) {
        if (stream.failed()) {
            return true;
        }
        if (acquire.expired()) {
            stream.error_ = std::make_error_code(std::errc::timed_out);
            return true;
        }
        auto& connection = http2_.connection();
        const auto submitted = stream.websocket_
            ? connection.submit_websocket_request_head(stream.websocket_->negotiation_, head.scheme_, *head.authority_, head.target_, head.headers_, head.field_source_)
            : connection.submit_request_head(head);
        if (submitted) {
            bind_http2_stream_id(stream, *submitted);
            return true;
        }
        const auto error = submitted.error();
        if (error == http_submit_status::peer_stream_limit_reached || error == http_submit_status::local_stream_capacity_reached) {
            return false;
        }
        if (error == http_submit_status::closed) {
            stream.retry_ = true;
            http2_.mark_draining();
        } else {
            stream.error_ = make_error_code(http_client_errc::invalid_request);
        }
        return true;
    };
    if (pending) {
        return submit(pending->head_);
    }
    client_prepared_request_scratch scratch;
    const auto head = pool_.policy().prepare_request(request, *stream.state_, scratch);
    if (submit(head)) {
        return true;
    }
    pending.emplace(head, std::move(scratch));
    return false;
}

task<bool> http_client_connection::execute_http2(const http_client_request_storage& request, const client_exchange_deadline_tracker& initial_deadlines, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& state_value) {
    if (request.is_upgrade()) {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "HTTP Upgrade requires HTTP/1.1");
    }
    auto& ex = state_value.ensure_exchange_control();
    for (int attempt_value = 0; attempt_value < 2; ++attempt_value) {
        client_exchange_deadline_tracker attempt_deadlines = initial_deadlines;
        const auto attempt_acquire = attempt_value == 0 ? attempt_deadlines.begin_acquire(acquire_timeout) : attempt_deadlines.begin_acquire();
        if (!http2_.usable()) {
            (void)co_await ensure_connected(attempt_deadlines, attempt_acquire, stop_token_value, state_value);
            if (protocol_ != protocol_type::http2) {
                co_return false;
            }
            (void)attempt_deadlines.begin_acquire(attempt_acquire);
        }

        http2_client_stream stream(*this, pool_.worker(), state_value, attempt_deadlines);
        stream.request_target_ = request.target();
        stream.websocket_ = request.websocket();
        stream.addresses_origin_ = pool_.policy().addresses_origin(request);
        stream.request_id_ = next_http2_request_id();
        state_value.transport_ = http_client_response_transport::http2;
        state_value.request_method_ = classify_http_method(request.method());
        ex.connection_index_ = index_;
        ex.connection_serial_ = serial_;
        ex.connection_generation_ = generation_;
        ex.request_id_ = stream.request_id_;
        register_http2_stream(stream);
        struct stream_registration final {
            http_client_connection& connection_;
            http2_client_stream& stream_;
            bool active_{true};
            void reset() noexcept {
                if (std::exchange(active_, false)) {
                    connection_.remove_http2_stream(stream_);
                }
            }
            ~stream_registration() {
                reset();
            }
        } registration{*this, stream};
        struct stream_cancel_context final {
            http_client_connection& connection_;
            http2_client_stream& stream_;
            static void cancel(void* target) noexcept {
                auto& ctx = *static_cast<stream_cancel_context*>(target);
                ctx.connection_.cancel_http2_stream(ctx.stream_, client_abort_reason::cancelled);
            }
        } cancel_context{*this, stream};
        http_client_response_cancellation cancellation(pool_, state_value, &cancel_context, &stream_cancel_context::cancel);
        cancellation.arm(stop_token_value);

        {
            std::optional<pending_http2_head> pending;
            while (!submit_http2_head(request, stream, attempt_acquire, pending)) {
                co_await http2_.capacity_signal().wait();
            }
        }

        const bool reused_session = stream.stream_id_ != 0 && http2_session_requests_ != 0;
        if (stream.stream_id_ != 0) {
            state_value.request_written_ = true;
#ifdef RUVIA_ENABLE_HTTP3
            state_value.note_alt_svc_request_start();
#endif
            stream.input_mark_ = http2_.input_reads();
            ex.stream_id_ = stream.stream_id_;
            capture_connection_info(state_value, reused_session);
            ++http2_session_requests_;
            stream.deadlines_.begin_exchange(false);
            schedule_http2_stream_timer(stream);
            worker_timer_registration head_write_timer;
            arm_http2_write_timer(head_write_timer, stream);
            if (request.has_body() && !request.body().empty()) {
                stream.request_body_pending_ = true;
                (void)co_await send_http2_request_data(stream, request.body(), http_stream_end::end_stream);
                stream.request_body_pending_ = false;
            } else {
                http2_.wake_writer();
                co_await http2_.wait_output_flushed(stream);
            }
            if (!state_value.head_ready_) {
                restart_http2_stream_read(stream);
            }
        }

        if (state_value.output() != nullptr && stream.stream_id_ != 0 && !stream.failed() && !stream.retry_) {
            co_await stream_http2_upload(stream);
        }
        while ((state_value.informational_active() || (!stream.complete_ && !stream.retry_)) && !stream.failed()) {
            if (state_value.tunnel_receive_ended() && state_value.tunnel()->output_.ended_ && !state_value.informational_active()) {
                stream.complete_ = true;
                break;
            }
            co_await stream.signal_.wait();
        }
        const bool retry = stream.retry_ && !stream.failed();
        const bool http11_required = stream.http11_required_ && !stream.failed();
        const auto error = stream.error_;
        const auto failure = stream.failure_;
        const auto submitted_stream_id = stream.stream_id_;
        registration.reset();
        const auto& total_timeout = initial_deadlines.total_deadline();
        const bool may_retry = attempt_value == 0 && !total_timeout.expired() && !stop_token_value.stop_requested();
        if (http11_required) {
            if (alpn_ == client_alpn::negotiate && pool_.prefers_http11() && !state_value.has_output() && may_retry) {
                continue;
            }
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "upstream requires HTTP/1.1 for this request");
        }
        if (submitted_stream_id == 0 && failure == nullptr && error == make_error_code(http_client_errc::io_error) && may_retry) {
            continue;
        }
        if (submitted_stream_id != 0 && reused_session && may_retry && can_retry_reused_connection_request(failure != nullptr ? http_client_failure_code(failure) : error, request, state_value)) {
            continue;
        }
        if (retry && (!state_value.has_output() || submitted_stream_id == 0) && attempt_value == 0 && !total_timeout.expired()) {
            state_value.reset_for_retry();
            continue;
        }
        if (retry) {
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/2 request was not processed by the server (GOAWAY or REFUSED_STREAM)");
        }
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
        if (error) {
            throw http_client_error(*error, http_client_error_message(*error));
        }
        co_return true;
    }
    throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/2 request retry exhausted");
}

task<bool> http_client_connection::send_http2_request_data(http2_client_stream& stream, std::string_view bytes, http_stream_end end_stream, const http_client_output_queue* upload) {
    worker_timer_registration write_timer;
    arm_http2_write_timer(write_timer, stream);
    const auto status = co_await http2_.send_data(stream, bytes, end_stream, http2_default_max_frame_size, upload);
    if (status == http2_client_data_status::submitted) {
        stream.deadlines_.on_send_progress(stream.state_->read_inactivity_suppressed());
        schedule_http2_stream_timer(stream);
    }
    if (status == http2_client_data_status::rejected && (upload != nullptr || !stream.complete_)) {
        stream.error_ = upload != nullptr ? make_error_code(http_client_errc::invalid_request) : make_error_code(http_client_errc::protocol_error);
        http2_.submit_reset(stream.stream_id_);
    }
    co_return status == http2_client_data_status::submitted && !http2_stream_write_stopped(stream, upload);
}

task<bool> http_client_connection::finish_http2_upload(http2_client_stream& stream, const http_client_output_queue& output) {
    worker_timer_registration write_timer;
    arm_http2_write_timer(write_timer, stream);
    http2_client_data_status finished{};
    if (const auto* upload = stream.state_->upload()) {
        finished = co_await http2_.finish_request(stream, upload->trailers_, &output);
    } else {
        finished = co_await http2_.send_data(stream, {}, http_stream_end::end_stream, 0, &output, &stream.tunnel_end_submitted_);
    }
    if (finished == http2_client_data_status::rejected) {
        stream.error_ = make_error_code(http_client_errc::invalid_request);
        http2_.submit_reset(stream.stream_id_);
        co_return false;
    }
    co_return finished == http2_client_data_status::submitted && !http2_stream_write_stopped(stream, &output);
}

task<void> http_client_connection::stream_http2_upload(http2_client_stream& stream) {
    return run_multiplexed_client_upload(
        *stream.state_,
        stream.signal_,
        multiplexed_client_upload_ops{
            .context_ = &stream,
            .wake_ = +[](void* target) noexcept {
        auto& target_stream = *static_cast<http2_client_stream*>(target);
        target_stream.signal_.notify();
        target_stream.connection_.http2_.state_signal().notify();
    },
            .stopped_ = +[](void* target) noexcept {
        const auto& target_stream = *static_cast<const http2_client_stream*>(target);
        return target_stream.failed() || target_stream.retry_;
    },
            .release_content_ = +[](void* target) noexcept {
        auto& target_stream = *static_cast<http2_client_stream*>(target);
        return target_stream.connection_.http2_.connection().release_request_content(target_stream.stream_id_) != http_request_content_release_status::closed;
    },
            .send_chunk_ = +[](void* target, std::string_view chunk) {
        auto& target_stream = *static_cast<http2_client_stream*>(target);
        return target_stream.connection_.send_http2_request_data(target_stream, chunk, http_stream_end::keep_open, target_stream.state_->output());
    },
            .finish_upload_ = +[](void* target) {
        auto& target_stream = *static_cast<http2_client_stream*>(target);
        return target_stream.connection_.finish_http2_upload(target_stream, *target_stream.state_->output());
    },
        });
}

// --- server push: pool policy over a connection's stream registry ---------------

// Optional heavy mode for accepted HTTP/2 server pushes.
struct http_client_push_state final {
    http_client_push_state(const worker_ref& worker_value, http2_push_request&& request) noexcept :
        promised_request_(std::move(request)),
        response_(worker_value) {}
    http_client_push_state(worker_ref&&, http2_push_request&&) = delete;
    http_client_push_state(const worker_ref&&, http2_push_request&&) = delete;

    http2_push_request promised_request_;
    http_client_response_handoff response_;
};

void http_client_push_state_deleter::operator()(http_client_push_state* state) const noexcept {
    delete state;
}

http_client_push_state& http_client_response_state::emplace_push_mode(http2_push_request&& request) {
    auto& box = mode_.emplace<http_client_charged_box<http_client_push_state, http_client_push_state_deleter>>(memory_domain_, memory_domain_.worker(), std::move(request));
    return *box;
}

http_client_push_state* http_client_response_state::push() noexcept {
    auto* box = std::get_if<http_client_charged_box<http_client_push_state, http_client_push_state_deleter>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

const http_client_push_state* http_client_response_state::push() const noexcept {
    const auto* box = std::get_if<http_client_charged_box<http_client_push_state, http_client_push_state_deleter>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

struct http_client_pool::http2_push_driver final {
    http2_push_driver(http_client_pool& pool, http_client_connection& connection, http_client_response response, http_client_response_state& state_value) :
        pool_(pool),
        connection_(connection),
        response_(std::move(response)),
        state_(state_value),
        stream_(
            connection,
            pool.worker_,
            state_value,
            client_exchange_deadline_tracker(
                operation_deadline(pool.config_.push_.timeout_),
                client_exchange_timeouts{.read_ = pool.config_.read_timeout_})) {}
    ~http2_push_driver() {
        if (registered_) {
            connection_.remove_http2_stream(stream_);
            --pool_.active_pushes_;
        }
    }
    http2_push_driver(const http2_push_driver&) = delete;
    http2_push_driver& operator=(const http2_push_driver&) = delete;

    http_client_pool& pool_;
    http_client_connection& connection_;
    http_client_response response_;
    http_client_response_state& state_;
    http2_client_stream stream_;
    bool registered_{false};
};

void http_client_pool::accept_http2_push(http_client_connection& connection, http2_push_promise_event&& promise) {
    const bool https = config_.scheme_ == http_scheme::https;
    if (!config_.push_.enabled_ || !connection.alias_route() || pushes_.size() >= config_.push_.max_queued_pushes_ || active_pushes_ >= config_.push_.max_concurrent_pushes_ || !http_ascii_equals_ignore_case(promise.request_.scheme_, https ? "https" : "http") || !http_authorities_equal(borrowed_text(promise.request_.authority_), borrowed_text(std::string_view(config_.authority_)), https ? 443 : 80)) {
        ++rejected_pushes_;
        connection.http2_.submit_reset(promise.promised_stream_id_);
        return;
    }
    try {
        http_client_response response(*this);
        auto& state_value = *response.state_;
        state_value.buffered_limit_ = config_.max_response_bytes_;
        auto& ex = state_value.ensure_exchange_control();
        ex.max_decompression_ratio_ = config_.max_decompression_ratio_;
        ex.max_decompressed_response_bytes_ = config_.max_decompressed_response_bytes_;
        state_value.transport_ = http_client_response_transport::http2;
        state_value.request_method_ = classify_http_method(promise.request_.method_);
        ex.connection_index_ = connection.index();
        ex.connection_serial_ = connection.serial();
        ex.connection_generation_ = connection.generation_;
        ex.stream_id_ = promise.promised_stream_id_;
        ex.request_id_ = connection.next_http2_request_id();
        const auto& push_mode = state_value.emplace_push_mode(std::move(promise.request_));
        auto driver = std::make_unique<http2_push_driver>(*this, connection, http_client_response(response.state_), state_value);
        driver->stream_.request_target_ = push_mode.promised_request_.target_;
        driver->stream_.request_id_ = ex.request_id_;
        driver->stream_.stream_id_ = promise.promised_stream_id_;
        driver->stream_.input_mark_ = connection.http2_.input_reads();
        connection.register_http2_stream(driver->stream_);
        driver->registered_ = true;
        ++active_pushes_;
        pushes_.push_back(http_client_push(std::move(response)));
        try {
            background_tasks_.spawn(run_http2_push(std::move(driver)));
        } catch (...) {
            pushes_.pop_back();
            throw;
        }
        ++received_pushes_;
    } catch (...) {
        ++rejected_pushes_;
        connection.http2_.submit_reset(promise.promised_stream_id_);
    }
}

task<void> http_client_pool::run_http2_push(std::unique_ptr<http2_push_driver> driver) {
    auto& stream = driver->stream_;
    auto& state_value = driver->state_;
    try {
        while ((!stream.complete_ || state_value.informational_active()) && !stream.failed()) {
            co_await stream.signal_.wait();
        }
        state_value.failure_ = stream.failure_;
        if (stream.error_) {
            state_value.failure_ = std::make_exception_ptr(http_client_error(*stream.error_, http_client_error_message(*stream.error_)));
        }
    } catch (...) {
        state_value.failure_ = std::current_exception();
        driver->connection_.http2_.submit_reset(stream.stream_id_);
    }
    if (state_value.failure_ != nullptr) {
        state_value.discard_failed_encoded_response();
    }
    driver.reset();
    state_value.complete_ = true;
    state_value.finish_exchange_control();
    state_value.head_signal_.notify();
    state_value.body_signal_.notify();
    state_value.space_signal_.notify();
}

}  // namespace ruvia::detail

namespace ruvia {
http_client_push::http_client_push(http_client_response response) noexcept :
    response_(std::move(response)) {}
http_client_push::http_client_push(http_client_push&& other) noexcept :
    response_(std::move(other.response_)) {}
http_client_push& http_client_push::operator=(http_client_push&& other) noexcept {
    if (this != &other) {
        release();
        response_ = std::move(other.response_);
    }
    return *this;
}
http_client_push::~http_client_push() {
    release();
}
void http_client_push::release() noexcept {
    if (auto* state_value = response_.state_; state_value != nullptr) {
        if (!state_value->memory_domain().worker().is_current()) {
            std::terminate();
        }
        if (auto* push_mode = state_value->push()) {
            push_mode->response_.release(response_);
        }
    }
    response_.release();
}
const http2_push_request& http_client_push::request() const& {
    const auto* state_value = response_.state_;
    const auto* push_mode = state_value != nullptr ? state_value->push() : nullptr;
    if (push_mode == nullptr) {
        throw std::logic_error("push owner has moved");
    }
    if (!state_value->memory_domain().worker().is_current()) {
        throw std::logic_error("push requires its owner worker");
    }
    return push_mode->promised_request_;
}
task<tl::expected<http_client_response, http_client_failure>> http_client_push::response(operation_options operation) & {
    auto* state_value = response_.state_;
    (void)request();
    auto& push_mode = *state_value->push();
    if (push_mode.response_.taken() || push_mode.response_.has_pending_receive()) {
        throw std::logic_error("push response has already been transferred or is active");
    }
    return push_mode.response_.receive(http_client_response(state_value), "HTTP push failed before its response head", std::move(operation));
}
}  // namespace ruvia
#endif
