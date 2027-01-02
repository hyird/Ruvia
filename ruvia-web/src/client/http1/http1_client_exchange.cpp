#include "client/http1/http1_client_exchange.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/buffer.hpp>
#include <asio/ssl/error.hpp>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "context/inline_storage.h"
#include "realtime/http_tunnel_session.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/http1_client_output.h"
#include "ruvia/failure_report.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_lifecycle.h"
#include "transport/tcp/client_tcp_transport.h"

namespace ruvia::detail {
namespace {

constexpr std::size_t response_read_chunk_bytes = 16384;
constexpr std::size_t max_response_read_chunk_bytes = 65536;

[[nodiscard]] http1_client_request_prepare_result prepare_client_head(http_client_pool& pool, const http_client_request_storage& request, const http_client_upload_config* upload, http_client_connection& connection) {
    client_prepared_request_scratch scratch;
    auto head = pool.policy().prepare_request(request, upload, scratch);
    auto origin = request.route().origin_;
    if (request.udp_tunnel()) {
        head.method_ = "GET";
        const auto authority = parse_http_authority(*head.authority_);
        if (!authority) {
            throw client_failure_exception(make_error_code(http_client_errc::invalid_request), "invalid CONNECT-UDP authority");
        }
        const http_origin_options options{.host_ = authority->host(), .port_ = authority->port()};
        origin = http_origin_view(pool.config().scheme_, options);
    }
    const auto target_policy = pool.config().request_target_policy_;
    const http1_client_send_buffer output{connection.write_buffer_, connection.transport_.secure() ? http_retained_string_bytes : 0};
    if (const auto* websocket = request.websocket()) {
        return encode_http1_websocket_request(origin, head.target_, websocket->key_, websocket->negotiation_, head.headers_, output, head.field_source_, target_policy);
    }
    return encode_http1_client_request(origin, head, output, {.request_target_policy_ = target_policy});
}

[[nodiscard]] std::array<asio::const_buffer, 1> single_part(std::string_view bytes) noexcept {
    return {asio::buffer(bytes)};
}

[[nodiscard]] std::span<const asio::const_buffer> prepare_upload_chunk(http_client_connection& connection, const http1_request_content_writer::chunk& chunk, std::span<asio::const_buffer, 3> parts) {
    const auto prefix = chunk.prefix();
    const auto payload = chunk.payload();
    if (prefix.empty()) {
        parts[0] = asio::buffer(payload);
        return parts.first(1);
    }
    const auto suffix = chunk.suffix();
    const auto overhead = prefix.size() + suffix.size();
    if (!connection.transport_.secure() || payload.size() > http_retained_string_bytes - overhead) {
        parts[0] = asio::buffer(prefix);
        parts[1] = asio::buffer(payload);
        parts[2] = asio::buffer(suffix);
        return parts;
    }
    // A framed chunk has a nonempty payload. All three sources are
    // independent of the connection's completed head or previous chunk.
    const auto output = prepare_http1_client_write(connection.write_buffer_, overhead + payload.size());
    std::memcpy(output.data(), prefix.data(), prefix.size());
    std::memcpy(output.data() + prefix.size(), payload.data(), payload.size());
    std::memcpy(output.data() + prefix.size() + payload.size(), suffix.data(), suffix.size());
    parts[0] = asio::buffer(output);
    return parts.first(1);
}

[[noreturn]] void throw_body_timeout() {
    throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/1 response body decoding timed out");
}

[[nodiscard]] bool opens_tunnel(const http_client_request_storage& request, const http1_parsed_client_response_head& head) noexcept {
    return request.is_tunnel() && (head.plan().connect_tunnel() || ((request.is_upgrade() || request.udp_tunnel() || request.websocket() != nullptr) && head.plan().protocol_upgrade()));
}

}  // namespace

task<void> http1_client_exchange::write(std::span<const asio::const_buffer> parts) {
    response_->flags_.request_written_ = true;
    const auto written = co_await connection_.transport_.write(parts, deadlines_.single_write_deadline());
    if (!written.ok()) {
        throw_http_client_transport_error(written, "upstream closed while receiving the HTTP request");
    }
    note_send_progress();
}

void http1_client_exchange::note_send_progress() {
    if (shared_inactivity_armed_) {
        deadlines_.on_send_progress(response_->informational_active());
        restart_inactivity();
    }
}

void http1_client_exchange::restart_inactivity() {
    inactivity_timer_.cancel();
    if (!shared_inactivity_armed_) {
        return;
    }
    const auto deadline = deadlines_.read_deadline();
    if (!deadline) {
        return;
    }
    arm_abort_timer(inactivity_timer_, *deadline);
}

void http1_client_exchange::stop_inactivity() noexcept {
    shared_inactivity_armed_ = false;
    deadlines_.suspend_read_inactivity();
    inactivity_timer_.cancel();
}

task<client_transport_result> http1_client_exchange::read_append(http_io_buffer& target, std::size_t max_bytes, bool apply_read_inactivity) {
    auto read_space = target.prepare_spare();
    if (read_space.empty() || (target.empty() && read_space.size() < max_bytes)) {
        read_space = target.prepare(max_bytes);
    } else {
        read_space = read_space.first((std::min)(max_bytes, read_space.size()));
    }
    auto read = co_await connection_.transport_.read_some(read_space, deadlines_.single_read_deadline(apply_read_inactivity));
    if (read.bytes_ != 0 && !response_->flags_.head_ready_) {
        // A concurrent write failure can close the socket and clear the buffer.
        response_->attempt().response_started_ = true;
    }
    if (!connection_.connected_) {
        if (read.ok() || read.status_ == client_transport_status::eof) {
            read.status_ = client_transport_status::io_failed;
        }
        throw_http_client_transport_error(read, "upstream closed the HTTP connection");
    }
    target.commit(read.bytes_);
    if (read.ok() || read.status_ == client_transport_status::eof) {
        co_return read;
    }
    throw_http_client_transport_error(read, "upstream closed the HTTP connection");
}

task<void> http1_client_exchange::run(const http_client_request_storage& request, const client_exchange_deadline_tracker& initial_deadlines, stop_token stop_token_value, http_client_response_state& state_value) {
    if (!request.is_upgrade() && !request.tunnel_protocol().empty() && !request.udp_tunnel() && request.websocket() == nullptr) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "Extended CONNECT requires HTTP/2");
    }
    response_ = &state_value;
    deadlines_ = initial_deadlines;
    deadlines_.begin_exchange(false);
    auto& connection = connection_;
    connection.transport_.reset_abort();
    next_nonzero_id(connection.generation_);
    struct exchange_generation final {
        http_client_connection& connection_;
        ~exchange_generation() {
            next_nonzero_id(connection_.generation_);
            connection_.http1_response_ = nullptr;
        }
    } exchange_generation_value{connection};
    const auto cancel_exchange = [&connection, generation = connection.generation_]() noexcept {
        connection.cancel(generation, client_abort_reason::cancelled);
    };
    http_client_response_cancellation cancellation(state_value, cancel_exchange);
    connection.http1_response_ = &state_value;
    state_value.exchange_control()->attempt_.emplace(pool_.worker());
    cancellation.arm(stop_token_value);

    auto* const upload = state_value.upload();
    auto& write_buffer = connection_.write_buffer_;
    auto prepared_result = prepare_client_head(pool_, request, upload ? &upload->config_ : nullptr, connection_);
    if (const auto* failure = std::get_if<http1_client_request_prepare_error>(&prepared_result)) {
        throw client_failure_exception(make_error_code(http_client_errc::invalid_request), http1_client_request_prepare_error_message(*failure));
    }
    auto& prepared = std::get<prepared_http1_client_request>(prepared_result);
    http1_client_response_parser parser(std::move(prepared).take_exchange_state());
    const auto immediate_bytes = http1_immediate_content(prepared.content(), prepared.continue_gated());
    const bool immediate_content = !immediate_bytes.empty();
#ifdef RUVIA_ENABLE_HTTP3
    state_value.note_alt_svc_request_start();
#endif
    if (!immediate_content) {
        co_await write(single_part(prepared.head()));
        write_buffer.clear_retaining_small();
    }
    if (upload == nullptr && !immediate_content) {
        co_await receive(request, state_value, parser);
        connection_.retain_idle_buffers();
        co_return;
    }
    task_group writers(pool_.worker());
    std::exception_ptr writer_failure;
    bool immediate_completed = false;
    // Until the final head, sending progress also restarts the read inactivity bound.
    shared_inactivity_armed_ = true;
    deadlines_.on_read_progress(false);
    restart_inactivity();
    std::array<asio::const_buffer, 2> parts;
    if (immediate_content) {
        parts[0] = asio::buffer(write_buffer.view());
        const bool separate = write_buffer.size() == prepared.head().size();
        if (separate) {
            parts[1] = asio::buffer(immediate_bytes);
        }
        writers.spawn(write_immediate(std::span(parts).first(separate ? 2 : 1), parser, immediate_completed, writer_failure));
    } else {
        writers.spawn(write_upload(state_value, http1_request_content_writer(prepared), parser, writer_failure));
    }
    worker_timer_registration upload_completion_timer;
    std::exception_ptr receive_failure;
    try {
        co_await receive(request, state_value, parser);
        state_value.flags_.complete_ = true;
        state_value.body_signal_.notify();
        if (immediate_content && !immediate_completed) {
            connection_.close();
        }
        if (upload != nullptr && !upload->output_.ended_ && !upload->output_.stopped_) {
            const auto& total = deadlines_.active_deadline();
            if (total.expired()) {
                connection_.cancel(connection_.generation_, client_abort_reason::timeout);
            } else if (const auto deadline = total.deadline()) {
                arm_abort_timer(upload_completion_timer, *deadline);
            }
        }
        if (upload != nullptr) {
            // An early response can finish before an upload blocked in the
            // socket. A queue stop wakes the producer, not that socket write.
            auto& output = upload->output_;
            while (!output.ended_ && !output.stopped_) {
                co_await output.space_.wait();
            }
            if (!output.ended_ && connection_.connected_) {
                connection_.close();
            }
        }
    } catch (...) {
        receive_failure = std::current_exception();
        // close() wakes a blocked upload before the writer joins and the
        // pool publishes the exchange failure. Preserve its actual cause.
        if (upload && !upload->output_.stopped_) {
            upload->failure_ = receive_failure;
        }
        connection_.close();
    }
    co_await writers.join();
    upload_completion_timer.cancel();
    connection_.retain_idle_buffers();
    const bool receive_decides_write = immediate_content && writer_failure && http_client_failure_code(writer_failure) == make_error_code(http_client_errc::io_error);
    if (writer_failure && !receive_decides_write) {
        std::rethrow_exception(writer_failure);
    }
    if (receive_failure) {
        std::rethrow_exception(receive_failure);
    }
    connection_.throw_if_aborted();
}

task<http1_parsed_client_response_head> http1_client_exchange::receive_response_head(const http_client_request_storage& request, http_client_response_state& state_value, http1_client_response_parser& parser, std::size_t& head_bytes) {
    auto& read_buffer = connection_.read_buffer_;
    for (;;) {
        connection_.throw_if_aborted();
        if (deadlines_.active_deadline().expired()) {
            throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP response head timed out");
        }
        auto parse_result = parser.parse(read_buffer.view());
        if (const auto* failure = parse_result.get_if<http1_client_response_parse_failure>()) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_error), http1_client_response_parse_error_message(failure->error()));
        }
        if (parse_result.holds<decode_need_input>()) {
            if (read_buffer.size() >= max_http_header_bytes) {
                throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP response head is too large");
            }
            const auto head_read_bytes = request.is_tunnel() ? response_read_chunk_bytes : std::clamp(read_buffer.capacity(), response_read_chunk_bytes, max_response_read_chunk_bytes);
            if (!(co_await read_append(read_buffer, head_read_bytes, !shared_inactivity_armed_)).ok()) {
                throw client_failure_exception(make_error_code(http_client_errc::io_error), "upstream closed before the HTTP response head");
            }
            if (shared_inactivity_armed_) {
                deadlines_.on_read_progress(false);
                restart_inactivity();
            }
            continue;
        }
        auto* parsed = parse_result.get_if<http1_parsed_client_response_head>();
        if (parsed == nullptr) {
            std::terminate();
        }
        if (!parsed->plan().informational()) {
            head_bytes = parse_result.consumed_bytes();
            co_return std::move(*parsed);
        }
        const bool closing = parsed->plan().close_policy() == http1_close_policy::close_after_response;
        const auto content_signal = parsed->plan().request_content_signal();
        state_value.retain_informational(std::move(*parsed).take_head(), content_signal);
        read_buffer.consume(parse_result.consumed_bytes());
        if (closing) {
            // RFC 9112 §9.6: stop the wire now, even if the callback suspends.
            // Full connection retirement would cancel that callback as well.
            stop_inactivity();
            if (auto* output = state_value.output()) {
                output->stop();
            }
            connection_.transport_.close();
        }
        if (state_value.has_informational_callback()) {
            if (shared_inactivity_armed_) {
                deadlines_.suspend_read_inactivity();
                inactivity_timer_.cancel();
            }
            auto delivery = acquire_lane(state_value.flags_.informational_active_, "HTTP informational callback is already active");
            try {
                co_await state_value.dispatch_informational(deadlines_.active_deadline());
            } catch (const client_failure_exception& error) {
                // Closing the connection also stops the callback. Keep the
                // transport cause instead of reporting a caller cancellation.
                if (error.code() == std::errc::operation_canceled) {
                    connection_.throw_if_aborted();
                }
                throw;
            }
            if (shared_inactivity_armed_) {
                deadlines_.on_read_progress(false);
                restart_inactivity();
            }
        }
        if (closing) {
            throw client_failure_exception(make_error_code(http_client_errc::io_error), "upstream closed before the final HTTP response head");
        }
    }
}

bool http1_client_exchange::publish_response_head(const http_client_request_storage& request, http_client_response_state& state_value, http1_parsed_client_response_head& head, std::size_t head_bytes) {
    if (auto* websocket = request.websocket()) {
        const auto negotiated = validate_http1_websocket_client_response(websocket->key_, websocket->negotiation_, head);
        if (!negotiated) {
            throw client_failure_exception(make_error_code(http_client_errc::handshake_rejected), "invalid HTTP/1 WebSocket handshake response", head.head().status());
        }
        websocket->selected_subprotocol_ = negotiated->selected_subprotocol_;
        websocket->compression_ = negotiated->compression_;
    }
    const auto& plan = head.plan();
    state_value.head_.content_length_ = head.head().content_length();
    const auto* framing = plan.framing();
    if (plan.connect_tunnel()) {
        state_value.head_.framing_ = http_client_response_framing::tunnel;
    } else if (plan.protocol_upgrade()) {
        state_value.head_.framing_ = http_client_response_framing::protocol_upgrade;
    } else {
        switch (framing->kind()) {
            case http1_framing_kind::known_length:
                state_value.head_.framing_ = http_client_response_framing::fixed_length;
                break;
            case http1_framing_kind::chunked:
                state_value.head_.framing_ = http_client_response_framing::chunked;
                break;
            case http1_framing_kind::close_delimited:
                state_value.head_.framing_ = http_client_response_framing::close_delimited;
                break;
            case http1_framing_kind::no_content:
                state_value.head_.framing_ = http_client_response_framing::none;
                break;
        }
    }
    stop_inactivity();
    const bool tunnel_opened = opens_tunnel(request, head);
    if (!tunnel_opened && (plan.connect_tunnel() || plan.protocol_upgrade())) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP tunnel and protocol upgrade responses require a dedicated API");
    }
    const http_client_final_head final_head{
        .status_ = head.head().received_status(),
        .protocol_version_ = head.head().protocol_version(),
        .request_content_signal_ = plan.request_content_signal(),
        .origin_target_ = pool_.policy().addresses_origin(request) ? std::optional(request.target()) : std::nullopt,
        .opens_tunnel_ = tunnel_opened,
    };
    state_value.set_headers(std::move(head).take_head().take_headers());
    connection_.read_buffer_.consume(head_bytes);
    publish_http_client_final_head(state_value, pool_.policy(), final_head, false);
    deadlines_.on_final_head(tunnel_opened, false);
    return tunnel_opened;
}

task<void> http1_client_exchange::receive_response_body(const http_client_request_storage& request, http_client_response_state& state_value, const http1_client_response_plan& plan, bool& head_notified) {
    auto& read_buffer = connection_.read_buffer_;
    const auto notify_head_once = [&]() noexcept {
        if (!head_notified) {
            head_notified = true;
            state_value.head_signal_.notify();
        }
    };
    const auto* framing = plan.framing();
    const auto body_framing = !plan.discards_content() ? *framing : framing->kind() == http1_framing_kind::chunked ? http1_message_framing::chunked()
        : framing->kind() == http1_framing_kind::close_delimited                                                   ? http1_message_framing::close_delimited()
                                                                                                                   : *framing;
    http1_body_decoder body_decoder(body_framing, {.obs_fold_ = http1_trailer_obs_fold::accept, .trailer_message_ = http1_trailer_message::response});
    if (plan.discards_content()) {
        body_decoder.discard_content();
    }

    const auto max_response_bytes = state_value.body_.buffered_limit_;
    const bool needs_transfer_scratch = framing->requires_consumption() && !plan.discards_content() && !framing->transfer_codings().empty();
    http_io_buffer output_storage;
    const auto transfer_output = needs_transfer_scratch ? output_storage.prepare(http_body_buffer_bytes) : std::span<char>{};
    std::uint64_t body_wire_consumed = 0;
    bool eof = false;
    for (;;) {
        if (!state_value.collecting_wire_body() && state_value.body_.pending_.size() >= max_response_bytes) {
            notify_head_once();
            co_await wait_for_body_space(state_value);
        }
        connection_.throw_if_aborted();
        const auto decode_step_bytes = (!needs_transfer_scratch && (head_notified || state_value.collecting_body())) ? max_response_read_chunk_bytes : http_body_buffer_bytes;
        const auto capacity = state_value.collecting_wire_body() ? decode_step_bytes : (std::min)(decode_step_bytes, max_response_bytes - state_value.body_.pending_.size());
        const auto decoded = [&] {
            try {
                return eof ? body_decoder.finish_input(read_buffer.view(), transfer_output, capacity) : body_decoder.decode(read_buffer.view(), transfer_output, capacity);
            } catch (const http_content_codec_error&) {
                throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/1 response body decoder failed");
            }
        }();
        const auto consumed = decoded.consumed_bytes();
        body_wire_consumed = saturating_add(body_wire_consumed, static_cast<std::uint64_t>(consumed));
        if (const auto* body = decoded.get_if<decode_output>()) {
            if (!state_value.append_received_body(body->text())) {
                throw client_failure_exception(make_error_code(http_client_errc::response_too_large), "HTTP response exceeds configured byte limit");
            }
        } else if (decoded.holds<http1_body_trailers>()) {
            state_value.set_trailers(body_decoder.extract_trailers());
        } else if (const auto* failure = decoded.get_if<http1_body_decode_failure>()) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_error), http1_body_decode_error_message(failure->error()));
        }
        read_buffer.consume(consumed);
        if (decoded.holds<decode_complete>()) {
            break;
        }
        if (!decoded.holds<decode_need_input>() || (consumed != 0 && !read_buffer.empty())) {
            continue;
        }
        if (eof) {
            throw std::logic_error("HTTP body decoder requested input after EOF");
        }
        if (state_value.awaiting_body_space()) {
            notify_head_once();
            co_await wait_for_body_space(state_value);
        }
        notify_head_once();
        std::size_t read_chunk_bytes = response_read_chunk_bytes;
        if (body_framing.kind() == http1_framing_kind::known_length) {
            const auto declared = body_framing.content_length();
            const auto remaining = declared > body_wire_consumed ? declared - body_wire_consumed : std::uint64_t{0};
            if (remaining > response_read_chunk_bytes) {
                const auto ceiling = (std::min)(max_response_read_chunk_bytes, (std::max)(response_read_chunk_bytes, max_response_bytes));
                read_chunk_bytes = static_cast<std::size_t>((std::min<std::uint64_t>)(remaining, ceiling));
            }
        }
        const auto read = co_await read_append(read_buffer, read_chunk_bytes);
        if (read.error_ == asio::ssl::error::stream_truncated) {
            throw client_failure_exception(make_error_code(http_client_errc::io_error), "upstream closed the TLS connection without close_notify");
        }
        eof = !read.ok();
    }
    const bool reusable = plan.close_policy() == http1_close_policy::allow_reuse && !request.is_connect() && read_buffer.empty();
    check_response_decode_deadline(state_value, deadlines_.active_deadline());
    deadlines_.on_receive_complete();
    if (!reusable) {
        connection_.close();
    }
}

task<void> http1_client_exchange::receive(const http_client_request_storage& request, http_client_response_state& state_value, http1_client_response_parser& parser) {
    std::size_t head_bytes = 0;
    auto head = co_await receive_response_head(request, state_value, parser, head_bytes);
    const auto plan = head.plan();
    const bool tunnel_opened = publish_response_head(request, state_value, head, head_bytes);
    bool head_notified = false;
    if (const auto* upload = state_value.upload(); tunnel_opened || (upload && !upload->output_.ended_)) {
        head_notified = true;
        state_value.head_signal_.notify();
    }
    if (tunnel_opened) {
        co_await run_tunnel(state_value);
        co_return;
    }
    co_await receive_response_body(request, state_value, plan, head_notified);
}

task<void> http1_client_exchange::wait_for_body_space(http_client_response_state& state_value) {
    deadlines_.suspend_read_inactivity();
    const auto& timeout = deadlines_.active_deadline();
    for (;;) {
        connection_.throw_if_aborted();
        // A concurrent writer can close without a transport abort (e.g.
        // a short upload). Do not wait for the consumer to drain a failed
        // exchange: run() joins the writer and propagates its original error.
        if (!connection_.connected_) {
            throw client_failure_exception(make_error_code(http_client_errc::io_error), "upstream closed the HTTP connection");
        }
        if (timeout.expired()) {
            throw_body_timeout();
        }
        if (state_value.flags_.abandoned_) {
            throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP response body was abandoned");
        }
        if (!state_value.awaiting_body_space()) {
            co_return;
        }
        worker_timer_registration timer;
        if (const auto deadline = timeout.deadline()) {
            arm_abort_timer(timer, *deadline);
        }
        co_await state_value.attempt().space_signal().wait();
    }
}

void http1_client_exchange::arm_abort_timer(worker_timer_registration& timer, std::chrono::steady_clock::time_point deadline) {
    // Ordinary disarming is silent. A cancelled callback means the worker
    // stopped its timer queue: wake socket and application-queue waits alike.
    if (!timer.schedule(pool_.worker(), deadline, [this, generation = connection_.generation_](worker_timer_status outcome) noexcept {
        connection_.cancel(generation, outcome == worker_timer_status::expired ? client_abort_reason::timeout : client_abort_reason::closing);
    })) {
        throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP/1 exchange");
    }
}

task<void> http1_client_exchange::write_tunnel_output(http_client_output_queue& output, client_tcp_tunnel& tunnel, std::exception_ptr& failure) {
    const bool secure = connection_.transport_.secure();
    try {
        while (!output.ended_ && !output.stopped_) {
            if (!output.chunk_ready() && !output.end_requested_) {
                co_await output.chunk_signal_.wait();
                continue;
            }
            const auto write_timeout = deadlines_.single_write_deadline();
            if (write_timeout.expired()) {
                connection_.cancel(connection_.generation_, client_abort_reason::timeout);
                connection_.throw_if_aborted();
            }
            worker_timer_registration write_timer;
            if (const auto deadline = write_timeout.deadline()) {
                arm_abort_timer(write_timer, *deadline);
            }
            const auto ending = output.end_requested_ && !output.chunk_ready() ? http_stream_end::end_stream : http_stream_end::keep_open;
            std::size_t completed_bytes = 0;
            std::error_code error;
            {
                const http_client_output_queue::chunk_lease chunk(output);
                const auto bytes_value = output.chunk_ready() ? chunk.view() : std::string_view{};
                error = co_await tunnel.write_bytes(bytes_value, ending, completed_bytes);
            }
#if defined(_WIN32)
            // Only the Windows tunnel writes directly to the socket/TLS
            // stream. POSIX uses client_tcp_transport::write, which counts it.
            pool_.wire_counters().sent_ += completed_bytes;
#endif
            write_timer.cancel();
            if (shared_inactivity_armed_ && completed_bytes != 0) {
                deadlines_.on_send_progress(false);
                restart_inactivity();
            }
            connection_.throw_if_aborted();
            if (error) {
                throw client_failure_exception(secure && is_tls_error(error) ? make_error_code(http_client_errc::tls_failed) : make_error_code(http_client_errc::io_error), error_code_text(error));
            }
            if (ending == http_stream_end::end_stream) {
                output.finish();
            } else {
                output.acknowledge_chunk();
            }
        }
    } catch (...) {
        if (!failure) {
            failure = std::current_exception();
            connection_.close();
        }
    }
}

task<void> http1_client_exchange::run_tunnel(http_client_response_state& state_value) {
    auto& connection = connection_;
    auto& tunnel_state = *state_value.tunnel();
    auto& output = tunnel_state.output_;
    const auto max_response_bytes = state_value.body_.buffered_limit_;
    task_group writers(pool_.worker());
    worker_timer_registration lifetime_timer;
    client_tcp_tunnel tunnel(connection.transport_);
    // Both halves run on this worker. Publish the first failure before
    // closing wakes either half, so a cancelled sibling cannot replace it.
    auto& failure = state_value.failure_;
    try {
        const auto& total = deadlines_.active_deadline();
        if (total.expired()) {
            connection.cancel(connection.generation_, client_abort_reason::timeout);
            connection.throw_if_aborted();
        }
        if (const auto deadline = total.deadline()) {
            arm_abort_timer(lifetime_timer, *deadline);
        }
        shared_inactivity_armed_ = deadlines_.active_inactivity_duration().has_value();
        restart_inactivity();
        writers.spawn(write_tunnel_output(output, tunnel, failure));
        auto& read_buffer = connection.read_buffer_;
        constexpr std::size_t read_chunk_bytes = 4096;
        for (;;) {
            while (state_value.body_.pending_.size() >= max_response_bytes && !state_value.flags_.abandoned_ && connection.connected_) {
                co_await state_value.attempt().space_signal().wait();
                connection.throw_if_aborted();
            }
            if (state_value.flags_.abandoned_) {
                throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "CONNECT tunnel abandoned");
            }
            if (!connection.connected_) {
                break;
            }
            const auto room = max_response_bytes - state_value.body_.pending_.size();
            if (!read_buffer.empty()) {
                const auto count = (std::min)(read_buffer.size(), room);
                state_value.append_in_flight_body(std::string_view(read_buffer.data(), count));
                read_buffer.consume(count);
                state_value.body_signal_.notify();
                continue;
            }
            const auto read = co_await read_append(read_buffer, (std::min)(read_chunk_bytes, room), false);
            // FIN leaves the opposite lane on the existing idle deadline.
            if (shared_inactivity_armed_ && read.bytes_ != 0) {
                deadlines_.on_read_progress(false);
                restart_inactivity();
            }
            if (!read.ok()) {
                if (read.error_ == asio::ssl::error::stream_truncated) {
                    throw client_failure_exception(make_error_code(http_client_errc::io_error), "upstream closed the TLS connection without close_notify");
                }
                tunnel_state.receive_ended_ = true;
                deadlines_.on_receive_complete();
                state_value.body_signal_.notify();
                break;
            }
        }
    } catch (...) {
        if (!failure) {
            failure = std::current_exception();
            connection.close();
        }
    }
    co_await writers.join();
    if (auto join = tunnel.join()) {
        co_await *join;
    }
    stop_inactivity();
    lifetime_timer.cancel();
    if (failure) {
        std::rethrow_exception(failure);
    }
    // After peer FIN the writer may be waiting only for a chunk. An abort
    // stops that queue without a socket completion to report its cause.
    connection.throw_if_aborted();
    connection.close();
    connection.retain_idle_buffers();
}

task<void> http1_client_exchange::write_immediate(std::span<const asio::const_buffer> parts, http1_client_response_parser& parser, bool& completed, std::exception_ptr& failure) {
    try {
        co_await write(parts);
        completed = true;
        const auto status = parser.complete_request_content();
        if (status == http1_client_request_content_completion_status::already_complete) {
            std::terminate();
        }
        connection_.write_buffer_.clear_retaining_small();
    } catch (...) {
        failure = std::current_exception();
        if (http_client_failure_code(failure) != make_error_code(http_client_errc::io_error)) {
            connection_.close();
        }
    }
    response_->exchange_control()->finish_body_write();
}

task<void> http1_client_exchange::write_upload(http_client_response_state& state_value, http1_request_content_writer writer, http1_client_response_parser& parser, std::exception_ptr& failure) {
    auto& upload = *state_value.upload();
    try {
        worker_timer_registration continue_timer;
        if (!upload.content_released_) {
            if (!continue_timer.schedule(pool_.worker(), deadline_after(upload.config_.continue_timeout_.value()), [this, &upload, &parser](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::cancelled) {
                    connection_.cancel(connection_.generation_, client_abort_reason::closing);
                } else if (!upload.output_.stopped_) {
                    parser.release_request_content();
                    upload.content_released_ = true;
                    upload.output_.notify_chunk();
                }
            })) {
                throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP request content");
            }
        }
        for (;;) {
            if (upload.output_.stopped_) {
                writer.abort();
                co_return;
            }
            connection_.throw_if_aborted();
            if (deadlines_.active_deadline().expired()) {
                throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP upload timed out");
            }
            if (!upload.content_released_ || (!upload.output_.chunk_ready() && !upload.output_.end_requested_)) {
                co_await upload.output_.chunk_signal_.wait();
                continue;
            }
            writer.release_content();
            continue_timer.cancel();
            if (upload.output_.chunk_ready()) {
                const http_client_output_queue::chunk_lease payload(upload.output_);
                const auto bytes = payload.view();
                const auto chunk = writer.plan_chunk(std::span<const char>(bytes.data(), bytes.size()));
                if (!chunk) {
                    throw client_failure_exception(make_error_code(http_client_errc::invalid_request), "HTTP upload content length mismatch");
                }
                std::array<asio::const_buffer, 3> parts;
                const auto write_parts = prepare_upload_chunk(connection_, *chunk, parts);
                co_await write(write_parts);
                if (upload.abandoned_) {
                    writer.abort();
                    co_return;
                }
                writer.commit_chunk();
                upload.output_.acknowledge_chunk();
                continue;
            }
            const auto ending = [&] {
                const auto required_bytes = upload.config_.content_length_ ? 0 : http1_last_chunk_prefix.size() + http1_trailer_section_terminator.size() + upload.trailers_.storage_bytes() + upload.trailers_.size() * http_field_line_overhead;
                const auto finish_buffer = prepare_http1_client_write(connection_.write_buffer_, required_bytes);
                const inline_http_header_views trailers(upload.trailers_);
                return writer.plan_finish(finish_buffer, trailers.view());
            }();
            if (!ending) {
                throw client_failure_exception(make_error_code(http_client_errc::invalid_request), "HTTP upload trailer or final length rejected");
            }
            struct completion_guard final {
                http_client_upload_state& upload_;
                explicit completion_guard(http_client_upload_state& value) :
                    upload_(value) {
                    upload_.output_.completion_pending_ = true;
                }
                ~completion_guard() {
                    upload_.output_.completion_pending_ = false;
                    upload_.output_.space_.notify();
                }
            } completion(upload);
            if (const auto bytes = *ending; !bytes.empty()) {
                co_await write(single_part(bytes));
                connection_.write_buffer_.clear_retaining_small();
            } else {
                // A fixed-length upload completes without a final wire chunk.
                note_send_progress();
            }
            // abandon() can win while the final chunk is in flight. Do not
            // resurrect the upload or authorize reuse on a late completion.
            if (upload.abandoned_) {
                writer.abort();
                co_return;
            }
            writer.commit_finish();
            const auto completed = parser.complete_request_content();
            if (completed == http1_client_request_content_completion_status::exchange_terminal && !state_value.flags_.head_ready_) {
                co_return;
            }
            upload.output_.finish();
            co_return;
        }
    } catch (...) {
        const auto upload_failure = std::current_exception();
        const bool preserve_response = !state_value.flags_.abandoned_ && connection_.transport_.abort_reason() == client_abort_reason::none && http_client_failure_code(upload_failure) == make_error_code(http_client_errc::io_error);
        // A complete early response stays readable, but the outstanding
        // write/finish still needs its own failure, not a generic cancellation.
        // If the reader closed the socket, its failure already woke the
        // producer. The cancelled write must not replace that cause on retry.
        if (!upload.failure_ && (preserve_response || (state_value.flags_.complete_ && !upload.output_.stopped_))) {
            upload.failure_ = upload_failure;
        }
        if (!upload.output_.stopped_) {
            failure = upload_failure;
            if (!preserve_response && !state_value.flags_.complete_ && state_value.failure_ == nullptr) {
                state_value.failure_ = failure;
            }
        }
        upload.output_.stop();
        if (!preserve_response) {
            connection_.close();
        }
    }
}

}  // namespace ruvia::detail
