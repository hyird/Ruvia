#include "server/http2/http2_session_internal.h"

#if defined(RUVIA_ENABLE_HTTP2)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/any_io_executor.hpp>
#include <asio/bind_executor.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>

#include "context/context_access.h"
#include "context/http_request_admission.h"
#include "context/response_coding_policy.h"
#include "file/response_file.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/detail/http_validated_trailers_access.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"
#include "ruvia/websocket_handshake_common.h"
#include "ruvia/worker_signal.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/worker_connections.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"
#include "server/multiplexed/multiplexed_stream_state.h"
#include "server/server_options.h"
#include "transport/tcp/server_socket_stream.h"

namespace ruvia::detail {
namespace {

struct response_output_target final {
    ::ruvia::http2_connection& connection_;
    worker_signal& writer_;
    http_stream_id stream_id_;
};

struct push_target final {
    http2_sans_io_session_engine& owner_;
    http_stream_id stream_id_;
};

template <typename fn_type>
[[nodiscard]] bool run_http2_protocol_no_throw(http2_sans_io_session_engine& engine, const http_server_options& options, std::string_view remote_address, fn_type&& fn) noexcept {
    try {
        fn();
        return true;
    } catch (const std::bad_alloc&) {
        options.connection_failure_.invoke(remote_address, std::current_exception());
        engine.terminate(std::make_error_code(std::errc::not_enough_memory));
        return false;
    } catch (...) {
        options.connection_failure_.invoke(remote_address, std::current_exception());
        engine.terminate(std::make_error_code(std::errc::io_error));
        return false;
    }
}

template <typename stream_type>
task<void> run_http2_sans_io_writer(stream_type& stream, http2_sans_io_session_engine& engine) {
    std::string write_scratch;
    for (;;) {
        while (engine.wants_write()) {
            engine.take_output(write_scratch);
            if (engine.write_failed()) {
                continue;
            }

            std::error_code write_error;
            {
                // The reader keeps the entry in its own phase (readiness,
                // awaiting a stream, active streams, or long_lived for an
                // RFC 8441 tunnel); this clock lets write_timeout close a peer
                // that stopped reading regardless. Every transfer renews it.
                const connection_scanner::entry::write_scope write_stall_clock(engine.scanner_entry());
                const auto progress = [&engine, &write_scratch](std::size_t written) noexcept {
                    engine.note_output_progress(write_scratch, written);
                };
                const auto write_result = co_await connection_gather_write(stream, std::array<asio::const_buffer, 1>{asio::buffer(write_scratch)}, progress);
                write_error = write_result.error_;
            }
            if (write_error) {
                engine.writer_write_failed(write_error);
                continue;
            }
            engine.output_write_completed();
            // Leave room for the frame header and string capacity growth, but keep retention bounded.
            http_clear_string_retaining_small(write_scratch, http2_data_output_credit_slots * http2_data_output_credit_bytes + 4096);
        }
        if (engine.writer_should_exit()) {
            co_return;
        }
        co_await engine.wait_for_write();
    }
}

template <typename stream_type>
task<http_connection_close> run_http2_sans_io_session_impl(stream_type& stream, asio::ip::tcp::socket& socket, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    auto executor = asio::any_io_executor(stream.get_executor());
    http2_sans_io_session_engine engine(executor, socket, routes_value, std::move(session_value));
    const adopted_prefix_account_scope prefix_scope(stream, engine.inbound_buffers());

    engine.writer_submitting();
    try {
        ruvia::async_start(run_http2_sans_io_writer(stream, engine), asio::bind_executor(executor, [&engine](std::exception_ptr exception) noexcept {
            engine.writer_completed(exception);
        }));
    } catch (...) {
        engine.writer_launch_failed();
        engine.terminate(std::make_error_code(std::errc::operation_canceled));
        throw;
    }

    std::error_code reader_terminal_error;
    std::exception_ptr reader_failure;
    try {
        engine.drain_events();
        if (!engine.connection_failed() && !initial_bytes.empty()) {
            (void)engine.feed_and_drain(initial_bytes);
        }
        engine.wake_writer();

        if (!engine.connection_failed() && !engine.terminated()) {
            std::array<char, 16384> read_buffer;
            for (;;) {
                engine.set_inactivity_phase();
                auto read_completion = co_await ruvia::async_asio<std::size_t>([&stream, &read_buffer](auto handler) mutable {
                    stream.async_read_some(asio::buffer(read_buffer), std::move(handler));
                });
                const auto error = read_completion.code();
                const auto bytes_read = read_completion.value();
                if (error || bytes_read == 0) {
                    reader_terminal_error = error ? error : std::make_error_code(std::errc::connection_reset);
                    if (reader_terminal_error == asio::error::eof) {
                        engine.peer_input_ended();
                    }
                    break;
                }
                const auto result_value = engine.feed_read(std::string_view(read_buffer.data(), bytes_read));
                engine.wake_writer();
                if (result_value == http2_feed_status::protocol_failure || engine.write_failed()) {
                    if (result_value == http2_feed_status::protocol_failure) {
                        reader_terminal_error = std::make_error_code(std::errc::protocol_error);
                    }
                    break;
                }
            }
        }
    } catch (...) {
        reader_failure = std::current_exception();
        reader_terminal_error = std::make_error_code(std::errc::operation_canceled);
    }

    if (!engine.terminated()) {
        if (!reader_terminal_error) {
            reader_terminal_error = engine.connection_failed() ? std::make_error_code(std::errc::protocol_error) : std::make_error_code(std::errc::connection_aborted);
        }
        engine.terminate(reader_terminal_error);
    }

    std::exception_ptr finish_failure;
    try {
        co_await engine.finish();
    } catch (...) {
        finish_failure = std::current_exception();
    }
    if (reader_failure != nullptr) {
        std::rethrow_exception(reader_failure);
    }
    if (finish_failure != nullptr) {
        std::rethrow_exception(finish_failure);
    }
    // A failed write leaves nothing to end gracefully. A clean peer end (FIN,
    // or TLS close_notify) earns this side's final GOAWAY and close alert. A
    // completed drain (request limit, or a timeout's drain at its
    // bound) or a connection error ended the session with GOAWAY while peer
    // frames may still arrive: close lingering (RFC 9113 §9.1, RFC 9112 §9.6).
    // Transport errors close at once, and so does a stopping worker, whatever
    // this mode.
    if (engine.write_failed()) {
        co_return http_connection_close::abort;
    }
    if (reader_terminal_error == asio::error::eof) {
        co_return http_connection_close::notify;
    }
    co_return engine.drain_finished() || engine.connection_failed() ? http_connection_close::linger : http_connection_close::abort;
}

}  // namespace

http2_sans_io_session_engine::http2_sans_io_session_engine(asio::any_io_executor executor, asio::ip::tcp::socket& socket, const route_table& routes_value, http2_sans_io_session_context session_value) :
    executor_(std::move(executor)),
    socket_(socket),
    routes_(routes_value),
    session_(std::move(session_value)),
    fallback_inbound_buffers_(session_.services().connection_lifecycle_value() != nullptr && session_.services().connection_lifecycle_value()->inbound_buffers() != nullptr ? std::nullopt : std::optional<inbound_buffer_account>(std::in_place, *session_.options().inbound_budget_, session_.options().server_.max_inbound_buffer_bytes_per_connection_)),
    inbound_buffers_(fallback_inbound_buffers_.has_value() ? &*fallback_inbound_buffers_ : session_.services().connection_lifecycle_value()->inbound_buffers()),
    base_services_(session_.services().with_inbound_buffers(*inbound_buffers_)),
    remote_address_(session_.services().remote_address()),
    connection_(ruvia::http2_connection::server({.frame_observer_ = session_.options().http2_frame_ ? +[](void* target, const http2_frame_metadata& metadata) noexcept {
                                                     auto& self = *static_cast<http2_sans_io_session_engine*>(target);
                                                     self.session_.options().http2_frame_(server_observation_access::http2_frame(self.base_services_.get_connection_info().connection_id(), metadata));
                                                 } : nullptr, .header_observer_ = session_.options().http2_headers_ ? +[](void* target, const http2_header_metadata& metadata) noexcept {
                                                     auto& self = *static_cast<http2_sans_io_session_engine*>(target);
                                                     self.session_.options().http2_headers_(server_observation_access::http2_headers(self.base_services_.get_connection_info().connection_id(), metadata));
                                                 } : nullptr, .observer_context_ = this, .request_target_policy_ = session_.options().server_.request_target_policy_})),
    write_signal_(session_.services().worker()),
    output_budget_(session_.services().worker()),
    handler_finished_(session_.services().worker()),
    writer_finished_(session_.services().worker()),
    admission_policy_(http_request_admission_policy::server(session_.options())),
    stream_runtimes_(),
    buffered_response_writer_(*this, connection_, stream_runtimes_, write_signal_, output_budget_, response_file_io{.worker_ = session_.services().worker(), .stop_ = session_.services().stop_token(), .timeout_ = session_.options().server_.write_timeout_}) {
    // A plaintext handoff reuses the HTTP/1 scanner entry. It now tracks a
    // multiplexed session, not an unadmitted HTTP/1 request-head read.
    base_services_.bind_routes(routes_);
    http_multiplex_progress_access::observe_retired_resets(connection_, [](void* target, http_stream_id stream_id) noexcept {
        static_cast<http2_data_output_budget*>(target)->reset_pending_write(stream_id);
    }, &output_budget_);
    session_.scanner_entry().bind_lifecycle(base_services_.connection_lifecycle_value());
    set_inactivity_phase();
    session_.scanner_entry().register_periodic_check(scanner_checks_, this, [](void* target, std::int64_t now_ms) noexcept {
        static_cast<http2_sans_io_session_engine*>(target)->expire_stream_deadlines(now_ms);
    }, [](void* target) noexcept {
        static_cast<http2_sans_io_session_engine*>(target)->request_drain();
    });
}

bool http2_sans_io_session_engine::wants_write() const noexcept {
    return connection_.wants_write();
}

void http2_sans_io_session_engine::take_output(std::string& output) {
    // Preserve assign() semantics when the caller reuses its scratch string. The
    // core batch operation only consumes output and invokes its observer after the
    // copy succeeds, so allocation failure leaves protocol bytes and budget intact.
    output.clear();
    (void)connection_.drain_output_batch(http2_data_output_credit_slots * http2_data_output_credit_bytes + 4096, output, [](void* context_value, http_stream_id stream_id, std::size_t payload_bytes) noexcept {
        static_cast<http2_data_output_budget*>(context_value)->note_data_output(stream_id, payload_bytes);
    }, &output_budget_);
    batch_frame_ = 0;
    batch_written_ = 0;
    output_budget_.begin_socket_write(output.size());
}

void http2_sans_io_session_engine::note_output_progress(std::string_view batch, std::size_t written) noexcept {
    // The codec drains whole frames, whereas TCP/TLS may stop anywhere.
    // Walk only newly accepted bytes; a partial frame keeps its header.
    while (batch_frame_ < written && batch_written_ < written) {
        const auto frame = *parse_http2_frame_header(as_bytes(batch.substr(batch_frame_)));
        auto begin = batch_frame_ + http2_frame_header_bytes;
        const auto end = begin + frame.length_;
        if (frame.type_ == static_cast<std::uint8_t>(http2_frame_type::data)) {
            std::size_t padding = 0;
            if ((frame.flags_ & 0x08U) != 0) {
                padding = static_cast<unsigned char>(batch[begin++]);
            }
            const auto first = (std::max)(begin, batch_written_);
            const auto last = (std::min)(end - padding, written);
            if (last > first) {
                if (auto* stream = stream_runtimes_.find(frame.stream_id_)) {
                    stream->note_response_body_written(last - first);
                }
            }
        }
        if (end > written) {
            break;
        }
        batch_frame_ = end;
    }
    batch_written_ = written;
}

bool http2_sans_io_session_engine::write_failed() const noexcept {
    return lifecycle_.write_failed();
}

bool http2_sans_io_session_engine::writer_should_exit() const noexcept {
    return lifecycle_.stopping() && active_handler_tasks_ == 0;
}

worker_signal::wait_operation http2_sans_io_session_engine::wait_for_write() {
    return write_signal_.wait();
}

void http2_sans_io_session_engine::output_write_completed() noexcept {
    output_budget_.reconcile(connection_, true);
    finish_drain_if_ready();
}

void http2_sans_io_session_engine::writer_write_failed(std::error_code error) noexcept {
    lifecycle_.mark_write_failed();
    terminate(error);
}

void http2_sans_io_session_engine::writer_submitting() noexcept {
    lifecycle_.mark_writer_submitted();
}

void http2_sans_io_session_engine::writer_launch_failed() noexcept {
    lifecycle_.mark_writer_launch_failed();
}

void http2_sans_io_session_engine::writer_completed(std::exception_ptr exception) noexcept {
    if (exception != nullptr) {
        lifecycle_.record_writer_failure(std::move(exception));
        terminate(std::make_error_code(std::errc::operation_canceled));
    }
    lifecycle_.mark_writer_done();
    writer_finished_.notify();
}

bool http2_sans_io_session_engine::connection_failed() const noexcept {
    return connection_.connection_error().has_value();
}

bool http2_sans_io_session_engine::terminated() const noexcept {
    return termination_.terminated();
}

bool http2_sans_io_session_engine::drain_finished() const noexcept {
    return drain_finished_;
}

void http2_sans_io_session_engine::request_drain() noexcept {
    // The scanner asks for a drain only when a connection timeout fired; it
    // recorded the close request before invoking this callback.
    const auto begin = [this]() noexcept {
        begin_drain();
    };
    const auto finish = [this]() noexcept {
        finish_drain_if_ready();
    };
    drain_timer_.request_timeout_drain(begin, finish);
}

void http2_sans_io_session_engine::begin_drain() noexcept {
    // closed: the connection already failed and its termination path runs.
    if (!run_http2_protocol_no_throw(*this, session_.options(), remote_address_, [this] {
        (void)connection_.begin_drain();
    })) {
        return;
    }
    wake_writer();
    arm_drain_timer();
}

void http2_sans_io_session_engine::arm_drain_timer() noexcept {
    // RFC 9113 §6.8 asks only for "at least one round-trip time" before the
    // final GOAWAY; nothing requires waiting for the PING ACK.
    drain_timer_.arm_if_needed(
        session_.services().worker(),
        termination_.terminated(),
        connection_.drain_final(),
        multiplexed_drain_round_trip_bound,
        this,
        +[](void* raw) noexcept {
        static_cast<http2_sans_io_session_engine*>(raw)->drain_timer_expired();
    },
        +[](void* raw) noexcept {
        static_cast<http2_sans_io_session_engine*>(raw)->terminate(std::make_error_code(std::errc::not_enough_memory));
    });
}

void http2_sans_io_session_engine::drain_timer_expired() noexcept {
    const auto finish_protocol = [this]() noexcept {
        // closed: the connection already failed and its termination path runs.
        return run_http2_protocol_no_throw(*this, session_.options(), remote_address_, [this] {
            (void)connection_.finish_drain();
        });
    };
    const auto wake = [this]() noexcept {
        wake_writer();
    };
    const auto finish = [this]() noexcept {
        finish_drain_if_ready();
    };
    drain_timer_.finish_expired_drain(true, termination_.terminated(), finish_protocol, wake, finish);
}

void http2_sans_io_session_engine::finish_drain_if_ready() noexcept {
    // The first GOAWAY of a server drain still admits in-flight streams; only the
    // final one (after the round trip or its time bound) lets the connection close.
    // A write in flight still owns the socket; its completion re-checks.
    const auto on_clean = [this]() noexcept {
        drain_finished_ = true;
        std::error_code error;
        socket_.cancel(error);
    };
    const auto on_timeout = [this]() noexcept {
        // A connection timeout's drain reached its bound with the write side
        // idle: cancel the remaining streams and end the session now. The
        // writer still flushes the final GOAWAY before the close alert.
        drain_finished_ = true;
        terminate(std::make_error_code(std::errc::timed_out));
    };
    drain_timer_.finish_if_ready(!drain_finished_ && connection_.drain_final() && !output_budget_.socket_write_in_flight(), stream_runtimes_.empty() && active_handler_tasks_ == 0 && !connection_.wants_write(), on_clean, on_timeout);
}

void http2_sans_io_session_engine::peer_input_ended() noexcept {
    base_services_.set_connection_close_reason(connection_close_reason::peer_eof);
    // RFC 9113 §6.8: "Endpoints SHOULD always send a GOAWAY frame before
    // closing a connection". The session closes either way; a failed
    // allocation only loses this frame.
    try {
        // closed: the connection already failed and its termination path runs.
        (void)connection_.finish_drain();
    } catch (...) {
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        return;
    }
    wake_writer();
}

void http2_sans_io_session_engine::set_inactivity_phase() noexcept {
    update_multiplexed_inactivity_phase(inactivity_phase_, session_.scanner_entry(), {
                                                                                         .peer_settings_received_ = connection_.peer_settings().has_value(),
                                                                                         .header_block_in_progress_ = connection_.header_block_in_progress(),
                                                                                         .stream_active_ = !stream_runtimes_.empty() || active_handler_tasks_ != 0,
                                                                                         .tunnel_active_ = tunnel_streams_ != 0,
                                                                                     });
}

void http2_sans_io_session_engine::expire_stream_deadlines(std::int64_t now_ms) noexcept {
    if (termination_.terminated()) {
        return;
    }
    expire_multiplexed_stream_deadlines(
        stream_runtimes_, now_ms, session_.options().server_,
        [this](const http2_sans_io_stream_runtime&) noexcept {
        return termination_.terminated();
    },
        [this](http_stream_id stream_id) noexcept {
        reset_event_stream(stream_id, http2_error_code::cancel);
    });
}

bool http2_sans_io_session_engine::mark_stream_tunnel(http_stream_id stream_id) noexcept {
    auto* runtime = stream_runtimes_.find(stream_id);
    if (runtime == nullptr || runtime->tunnel()) {
        return false;
    }
    runtime->mark_tunnel();
    ++tunnel_streams_;
    return true;
}

void http2_sans_io_session_engine::remove_stream_runtime(http_stream_id stream_id) noexcept {
    if (stream_runtimes_.erase_with(stream_id, [this](const http2_sans_io_stream_runtime& runtime) noexcept {
        if (runtime.tunnel()) {
            --tunnel_streams_;
        }
    })) {
        set_inactivity_phase();
    }
}

http2_feed_status http2_sans_io_session_engine::feed_read(std::string_view bytes_value) {
    const bool initial = !connection_.peer_settings().has_value() || connection_.header_block_in_progress();
    const auto progress = connection_.received_stream_progress();
    const auto result_value = feed_and_drain(bytes_value);
    if (initial || connection_.received_stream_progress() != progress) {
        session_.scanner_entry().touch();
    }
    return result_value;
}

void http2_sans_io_session_engine::wake_writer() noexcept {
    if (connection_.wants_write() || writer_should_exit()) {
        write_signal_.notify();
    }
}

void http2_sans_io_session_engine::terminate(std::error_code error) noexcept {
    if (!termination_.terminate(error)) {
        return;
    }
    if (auto* lifecycle = base_services_.connection_lifecycle_value(); lifecycle != nullptr && (!drain_finished_ || error == std::errc::timed_out)) {
        lifecycle->note_error(error);
    }
    output_budget_.wake();
    std::error_code ignored;
    socket_.cancel(ignored);
    stream_runtimes_.for_each([](http2_sans_io_stream_runtime& runtime) {
        if (auto* signal = runtime.signal()) {
            signal->stop();
        }
    });
    write_signal_.notify();
}

void http2_sans_io_session_engine::reset_stream_no_throw(http_stream_id stream_id, http2_error_code error) noexcept {
    auto* runtime = stream_runtimes_.find(stream_id);
    if (runtime != nullptr) {
        runtime->discard_unread_body();
    }
    (void)run_http2_protocol_no_throw(*this, session_.options(), remote_address_, [this, stream_id, error, runtime] {
        (void)connection_.submit_reset(stream_id, error);
        if (runtime != nullptr) {
            if (auto* signal = runtime->signal()) {
                signal->stop();
            }
        }
    });
    output_budget_.release_and_reconcile(stream_id, connection_);
    output_budget_.wake();
    wake_writer();
}

bool http2_sans_io_session_engine::push_request(http_stream_id associated_stream_id, http_request_head_view request) {
    auto* parent_value = stream_runtimes_.find(associated_stream_id);
    const auto* head = parent_value != nullptr ? parent_value->request_head() : nullptr;
    if (head == nullptr || (associated_stream_id & 1U) == 0) {
        return false;
    }
    const auto original = head->request_view();
    if (!http_ascii_equals_ignore_case(original.scheme_, request.scheme_) || !http_authorities_equal(borrowed_text(original.authority_), request.authority_.value_or(borrowed_text()), http_ascii_equals_ignore_case(original.scheme_, "https") ? 443 : 80)) {
        throw std::invalid_argument("push request must use its associated request origin");
    }
    auto promised = connection_.submit_push_request(associated_stream_id, request);
    if (!promised) {
        if (promised.error() == http2_push_submit_error::invalid_request) {
            throw std::invalid_argument("invalid HTTP/2 push request");
        }
        return false;
    }
    auto& promised_event = *promised;
    const auto id = promised_event.stream_id();
    http2_sans_io_stream_runtime* runtime = nullptr;
    try {
        runtime = resolve_stream_route(std::move(promised_event));
        if (runtime == nullptr) {
            throw std::logic_error("HTTP/2 push dispatch admission failed");
        }
    } catch (...) {
        reset_stream_no_throw(id, http2_error_code::cancel);
        remove_stream_runtime(id);
        throw;
    }
    runtime->bind_push_parent(associated_stream_id);
    runtime->body_queue().mark_ended();
    runtime->publish_trailers();
    has_pushed_streams_ = true;
    if (!admit_stream(id)) {
        reset_event_stream(id, http2_error_code::cancel);
        return false;
    }
    wake_writer();
    return true;
}

struct http2_sans_io_session_engine::dispatch_adapter final {
    using body_reader_type = http2_sans_io_request_body_reader;
    using response_sink_type = http2_sans_io_response_stream_sink;
    using tunnel_transport_type = http2_sans_io_tunnel_transport;

    http2_sans_io_session_engine& engine_;
    http_stream_id stream_id_;
    http2_sans_io_stream_runtime& runtime_;
    multiplexed_stream_signal& signal_;
    bool connect_pending_;

    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] http2_buffered_response_writer& writer() const noexcept {
        return engine_.buffered_response_writer_;
    }
    void emplace_body_reader(std::optional<body_reader_binding<body_reader_type>>& storage, http_interim_response_output* continue_output) const {
        storage.emplace(engine_.session_.services().worker(), engine_.connection_, stream_id_, runtime_, signal_, engine_.write_signal_, continue_output);
    }
    void emplace_response_sink(std::optional<response_sink_type>& storage, http_known_method method, worker_codecs& codecs, http_response_coding_selection coding, const compression_config* compression) const {
        storage.emplace(engine_.connection_, stream_id_, runtime_, engine_.write_signal_, signal_, engine_.output_budget_, writer(), method, codecs, coding, compression);
    }
    void reset_stream(bool cancelled) const noexcept {
        engine_.reset_stream_no_throw(stream_id_, cancelled ? http2_error_code::cancel : http2_error_code::internal_error);
    }
    [[nodiscard]] bool stream_aborted() const noexcept {
        return engine_.connection_.stream_aborted(stream_id_);
    }
    [[nodiscard]] bool reject_replay_unsafe_early_request() const noexcept {
        return false;
    }
    [[nodiscard]] bool can_accept_tunnel() const noexcept {
        return connect_pending_;
    }
    [[nodiscard]] bool can_accept_websocket() const noexcept {
        return true;
    }
    void submit_connect_head(const http_response& head_response) const {
        if (engine_.connection_.submit_connect_response_head(stream_id_, head_response, detail::current_http_date_seconds()) != http_submit_status::accepted || !engine_.mark_stream_tunnel(stream_id_)) {
            throw std::invalid_argument("HTTP/2 CONNECT response head rejected");
        }
    }
    [[nodiscard]] auto validate_websocket(const http_request& req, websocket_handshake_validation_options opts) const {
        return engine_.connection_.validate_websocket_handshake(stream_id_, req, opts);
    }
    [[nodiscard]] websocket_extended_connect_negotiation submit_websocket(const http_request& req, const websocket_handshake_validation_result& validation, websocket_server_handshake_options opts) const {
        const auto result = engine_.connection_.submit_websocket_handshake(stream_id_, req, validation, opts, detail::current_http_date_seconds());
        if (!result || !engine_.mark_stream_tunnel(stream_id_)) {
            throw std::invalid_argument("HTTP/2 WebSocket handshake rejected");
        }
        return *result;
    }
    [[nodiscard]] tunnel_transport_type finish_upgrade_commit(http_status_code status, context& context_value, http_response_tail& tail) const {
        const auto set_phase = [this]() noexcept {
            engine_.set_inactivity_phase();
        };
        const auto wake = [this]() noexcept {
            engine_.wake_writer();
        };
        commit_multiplexed_upgrade_common(runtime_, context_value, tail, engine_.session_.options().access_log_, status, set_phase, wake);
        return tunnel_transport_type(engine_, engine_.connection_, stream_id_, runtime_.body_queue(), signal_, engine_.write_signal_, engine_.output_budget_);
    }
    void prepare_response_stream_dispatch() const noexcept {
        if (engine_.connection_.stream_aborted(stream_id_)) {
            signal_.stop();
        }
    }
};

task<void> http2_sans_io_session_engine::dispatch_one(http_stream_id stream_id) {
    struct stream_cleanup_guard final {
        http2_sans_io_session_engine& engine_;
        http_stream_id stream_id_;
        ~stream_cleanup_guard() noexcept {
            if (auto* runtime = engine_.stream_runtimes_.find(stream_id_)) {
                runtime->discard_body();
                if (!engine_.connection_.stream_aborted(stream_id_)) {
                    // RFC 9113 §8.1: once the response sent END_STREAM, a still-open
                    // request half is closed with NO_ERROR; an unfinished stream is
                    // cancelled.
                    engine_.reset_stream_no_throw(stream_id_, runtime->response_ended() ? http2_error_code::no_error : http2_error_code::cancel);
                }
            }
            engine_.output_budget_.release_and_reconcile(stream_id_, engine_.connection_);
            engine_.remove_stream_runtime(stream_id_);
            engine_.wake_writer();
        }
    } cleanup{*this, stream_id};
    try {
        const auto& options = session_.options();
        const auto request_start = options.access_log_.callback_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        co_await multiplexed_dispatch_turn(session_.services().worker());
        auto* stream_runtime = stream_runtimes_.find(stream_id);
        auto* request_head = stream_runtime != nullptr ? stream_runtime->request_head() : nullptr;
        if (request_head == nullptr) {
            co_return;
        }
        if (!stream_runtime->route_selected()) {
            reset_stream_no_throw(stream_id, http2_error_code::internal_error);
            co_return;
        }
        auto* stream_signal = stream_runtime->signal();
        if (stream_signal == nullptr) {
            reset_stream_no_throw(stream_id, http2_error_code::internal_error);
            co_return;
        }
        http_request request = request_head->build_request();
        response_output_target output_target{connection_, write_signal_, stream_id};
        http_interim_response_output interim_output(&output_target, [](void* raw, const http_interim_response_head& head) {
            auto& target = *static_cast<response_output_target*>(raw);
            const auto status = target.connection_.submit_interim_response_head(target.stream_id_, head);
            if (status != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/2 interim response rejected");
            }
            target.writer_.notify();
        }, base_services_.worker());
        http_connection_advertisement_output advertisements(&output_target, [](void* raw, std::span<const std::string_view> origins) -> bool {
            auto& target = *static_cast<response_output_target*>(raw);
            const auto notify = [&target]() noexcept {
                target.writer_.notify();
            };
            return finish_multiplexed_advertisement_submit(target.connection_.submit_origin_advertisement(origins), "HTTP/2 ORIGIN advertisement rejected", notify);
        }, [](void* raw, std::string_view value) -> bool {
            auto& target = *static_cast<response_output_target*>(raw);
            const auto notify = [&target]() noexcept {
                target.writer_.notify();
            };
            return finish_multiplexed_advertisement_submit(target.connection_.submit_alternative_service_advertisement(target.stream_id_, {}, value), "HTTP/2 ALTSVC advertisement rejected", notify);
        });
        push_target push_target_value{*this, stream_id};
        http_push_output push_output(&push_target_value, [](void* raw, http_request_head_view promised_request) -> bool {
            auto& target = *static_cast<push_target*>(raw);
            return target.owner_.push_request(target.stream_id_, promised_request);
        });
        const auto expectation_plan = request_head->expectation_plan(http_unsupported_expectation_policy::reject);
        auto admission_services = base_services_.make_request_services();
        const auto& initial = request_head->snapshot();
        auto reset_request = [this, stream_id](request_reset_code error) noexcept {
            const auto* code = std::get_if<http2_error_code>(&error);
            reset_stream_no_throw(stream_id, code != nullptr ? *code : http2_error_code::cancel);
        };
        const auto request_priority = [stream_runtime]() noexcept {
            return stream_runtime->priority();
        };
        request_stream_control stream_control{.reset_ = reset_request, .priority_ = request_priority};
        context_request_transport request_transport;
        context_request_body_binding initial_body_binding;
        bind_multiplexed_request_services(
            admission_services, request_transport, initial_body_binding, *stream_runtime, initial, (stream_id & 1U) != 0 ? std::optional(initial.initial_end_stream_) : std::nullopt, false, stream_control,
            {
                .interim_output_ = &interim_output,
                .connection_advertisements_ = &advertisements,
                .push_output_ = &push_output,
            });

        co_await dispatch_multiplexed_request_stream(
            dispatch_adapter{
                .engine_ = *this,
                .stream_id_ = stream_id,
                .runtime_ = *stream_runtime,
                .signal_ = *stream_signal,
                .connect_pending_ = initial.connect_pending_,
            },
            *stream_runtime, *stream_signal, request, expectation_plan, request_start, initial.connect_pending_, admission_policy_, admission_services, interim_output, routes_, options, session_.scanner_entry(), *inbound_buffers_, remote_address_);
    } catch (...) {
        const auto failure = std::current_exception();
        if (!connection_.stream_aborted(stream_id)) {
            reset_stream_no_throw(stream_id, http2_error_code::internal_error);
        }
        session_.options().connection_failure_.invoke(remote_address_, failure);
    }
}

bool http2_sans_io_session_engine::admit_stream(http_stream_id stream_id) {
    auto* runtime = stream_runtimes_.find(stream_id);
    if (runtime == nullptr) {
        return false;
    }
    struct admission_adapter final {
        http2_sans_io_session_engine* engine_;
        http_stream_id stream_id_;

        void after_begin_dispatch(multiplexed_stream_signal&) const noexcept {}
        [[nodiscard]] const asio::any_io_executor& executor() const noexcept {
            return engine_->executor_;
        }
        [[nodiscard]] task<void> make_task() const {
            return engine_->dispatch_one(stream_id_);
        }
        void on_task_finished(std::exception_ptr exception) const noexcept {
            if (exception != nullptr) {
                // dispatch_one() contains its failures, so this is a broken invariant: the session's stream state is no longer trusted and the session ends. HTTP/3 keeps its connection, restoring the one stream outside the coroutine.
                if (auto* lifecycle = engine_->base_services_.connection_lifecycle_value()) {
                    lifecycle->note_exception(exception);
                }
                engine_->session_.options().connection_failure_.invoke(engine_->remote_address_, std::move(exception));
                engine_->terminate(std::make_error_code(std::errc::operation_canceled));
            }
        }
        void on_launch_failed() const noexcept {
            if (auto* stream_runtime = engine_->stream_runtimes_.find(stream_id_)) {
                stream_runtime->discard_body();
            }
        }
        void set_inactivity_phase() const noexcept {
            engine_->set_inactivity_phase();
        }
        void finish_drain_if_ready() const noexcept {
            engine_->finish_drain_if_ready();
        }
        void wake_writer() const noexcept {
            engine_->wake_writer();
        }
    };
    return admit_multiplexed_stream(admission_adapter{this, stream_id}, *runtime, session_.services().worker(), termination_, active_handler_tasks_, handler_finished_, session_.options(), remote_address_);
}

void http2_sans_io_session_engine::reset_event_stream(http_stream_id stream_id, http2_error_code error) noexcept {
    const auto* runtime = stream_runtimes_.find(stream_id);
    const bool dispatched = runtime != nullptr && runtime->dispatched();
    reset_stream_no_throw(stream_id, error);
    if (!dispatched) {
        remove_stream_runtime(stream_id);
    }
}

http2_sans_io_stream_runtime* http2_sans_io_session_engine::resolve_stream_route(http_stream_request_head_event&& message_head) {
    const auto id = message_head.stream_id();
    auto& runtime = *stream_runtimes_.try_emplace(id, id, inbound_buffers_).first;
    if (!runtime.hold_request_head(std::move(message_head))) {
        return nullptr;
    }
    return runtime.select_route(routes_, static_cast<bool>(base_services_.request_stream()), *runtime.request_head()) ? &runtime : nullptr;
}

void http2_sans_io_session_engine::on_message_head(http_stream_request_head_event& message_head) {
    const auto& options = session_.options();
    const auto stream_id = message_head.stream_id();
    base_services_.note_connection_request();
    ++accepted_request_heads_;
    if (!connection_.draining() && options.server_.max_requests_per_connection_.has_value() && accepted_request_heads_ >= *options.server_.max_requests_per_connection_) {
        begin_drain();
    }
    auto* stream_runtime = resolve_stream_route(std::move(message_head));
    if (stream_runtime == nullptr) {
        reset_event_stream(stream_id, http2_error_code::internal_error);
        return;
    }
    // An accepted stream ends the stream-less idle wait (awaiting_stream),
    // even when it starts and ends within this input batch.
    set_inactivity_phase();
    const auto& snapshot = stream_runtime->request_head()->snapshot();
    if (snapshot.priority_update_.has_value()) {
        stream_runtime->set_priority(snapshot.priority_update_->request_priority());
    }
    if (!snapshot.connect_pending_) {
        stream_runtime->prepare_request_body(snapshot, admission_policy_, session_.scanner_entry().last_active_ms());
    }
    if (!admit_stream(stream_id)) {
        reset_event_stream(stream_id, http2_error_code::internal_error);
    }
}

void http2_sans_io_session_engine::on_body_chunk(http_stream_data_event& body_chunk) {
    const auto& options = session_.options();
    const auto stream_id = body_chunk.stream_id();
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    if (stream_runtime == nullptr) {
        (void)std::move(body_chunk).take_credit();
        wake_writer();
        return;
    }
    // The reader stamped its scanner entry when this input arrived.
    stream_runtime->note_request_body_progress(session_.scanner_entry().last_active_ms());
    if (!stream_runtime->route_selected()) {
        (void)std::move(body_chunk).take_credit();
        reset_event_stream(stream_id, http2_error_code::internal_error);
        return;
    }
    // Response END_STREAM only closes the send half. Until dispatch retires
    // the handler can still read request DATA, subject to the usual limits.
    if (stream_runtime->body_failure().has_value()) {
        (void)std::move(body_chunk).take_credit();
        wake_writer();
        return;
    }
    if (!stream_runtime->dispatched()) {
        (void)std::move(body_chunk).take_credit();
        reset_event_stream(stream_id, http2_error_code::internal_error);
        return;
    }
    const auto cancel_stream = [this, stream_id]() noexcept {
        reset_event_stream(stream_id, http2_error_code::cancel);
    };
    const auto wake = [this]() noexcept {
        wake_writer();
    };
    store_multiplexed_request_body_chunk(*stream_runtime, body_chunk, options.server_.max_buffered_body_bytes_, cancel_stream, wake);
}

void http2_sans_io_session_engine::on_tunnel_data(http_stream_data_event& tunnel_data) {
    const auto& options = session_.options();
    const auto stream_id = tunnel_data.stream_id();
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    auto* signal = stream_runtime != nullptr ? stream_runtime->signal() : nullptr;
    if (stream_runtime == nullptr || signal == nullptr) {
        (void)std::move(tunnel_data).take_credit();
        wake_writer();
        return;
    }
    if (!stream_runtime->allows_tunnel_data(static_cast<bool>(base_services_.request_stream()))) {
        // Only a CONNECT that no tunnel route will accept lacks a streaming body:
        // its optimistic DATA is never consumed, so return the credit at once.
        (void)std::move(tunnel_data).take_credit();
        wake_writer();
        return;
    }
    const auto cancel_stream = [this, stream_id]() noexcept {
        reset_event_stream(stream_id, http2_error_code::cancel);
    };
    store_multiplexed_tunnel_bytes(*stream_runtime, tunnel_data, options.server_.max_buffered_body_bytes_, cancel_stream);
}

void http2_sans_io_session_engine::on_tunnel_end(const http_stream_tunnel_end_event& tunnel_end) noexcept {
    if (auto* stream_runtime = stream_runtimes_.find(tunnel_end.stream_id())) {
        stream_runtime->body_queue().mark_ended();
        if (auto* signal = stream_runtime->signal()) {
            signal->wake();
        }
    }
}

void http2_sans_io_session_engine::on_message_end(http_stream_message_end_event& message_end) {
    const auto stream_id = message_end.stream_id();
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    if (stream_runtime == nullptr) {
        if (!connection_.stream_aborted(stream_id)) {
            reset_event_stream(stream_id, http2_error_code::internal_error);
        }
        return;
    }
    stream_runtime->mark_request_body_closed();
    const auto trailer_budget = http_stream_event_access::trailer_budget(message_end);
    if (http_validated_trailers_access::adopt_validated(stream_runtime->trailers(), std::move(message_end).take_trailers(), trailer_budget) != http_request_trailer_status::accepted) {
        throw std::logic_error("HTTP/2 decoder published invalid request trailers");
    }
    stream_runtime->body_queue().mark_ended();
    if (auto* signal = stream_runtime->signal()) {
        signal->wake();
    } else if (!admit_stream(stream_id)) {
        reset_event_stream(stream_id, http2_error_code::internal_error);
    }
}

void http2_sans_io_session_engine::on_stream_closed(const http_stream_closed_event& stream_closed) noexcept {
    const auto stream_id = stream_closed.stream_id();
    if (has_pushed_streams_) {
        stream_runtimes_.for_each([this, stream_id](http2_sans_io_stream_runtime& child_value) {
            if (child_value.push_parent() == stream_id) {
                reset_stream_no_throw(child_value.stream_id(), http2_error_code::cancel);
                if (auto* child_signal = child_value.signal()) {
                    child_signal->wake();
                }
            }
        });
    }
    output_budget_.release_and_reconcile(stream_id, connection_);
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    auto* signal = stream_runtime != nullptr ? stream_runtime->signal() : nullptr;
    if (signal != nullptr) {
        if (connection_.stream_aborted(stream_id)) {
            stream_runtime->discard_unread_body();
            output_budget_.wake();
            signal->stop();
        } else {
            signal->wake();
        }
    } else {
        remove_stream_runtime(stream_id);
    }
}

void http2_sans_io_session_engine::drain_events() {
    for (;;) {
        auto event = connection_.next_event();
        if (!event.has_value()) {
            break;
        }
        if (auto* request_head = event->request_head()) {
            on_message_head(*request_head);
        } else if (auto* data = event->data()) {
            if (data->kind() == http_stream_data_kind::tunnel) {
                on_tunnel_data(*data);
            } else {
                on_body_chunk(*data);
            }
        } else if (const auto* tunnel_end = event->tunnel_end()) {
            on_tunnel_end(*tunnel_end);
        } else if (auto* message_end = event->message_end()) {
            on_message_end(*message_end);
        } else if (const auto* stream_closed = event->stream_closed()) {
            on_stream_closed(*stream_closed);
        } else if (const auto* update = event->priority_update(); update != nullptr) {
            if (auto* runtime = stream_runtimes_.find(update->element_id_)) {
                runtime->set_priority(update->fields_.request_priority());
            }
        }
    }
    // SETTINGS and WINDOW_UPDATE can restore DATA capacity without publishing
    // an application event; wake only the streams marked dirty by the engine.
    wake_multiplexed_output_waiters(connection_, stream_runtimes_);
}

http2_feed_status http2_sans_io_session_engine::feed_and_drain(std::string_view bytes_value) {
    // Once per read, outside the retry loop below, which feeds the same bytes again.
    if (const auto observer = session_.options().http2_input_) {
        observer(server_observation_access::http2_input(base_services_.get_connection_info().connection_id(), std::as_bytes(std::span(bytes_value.data(), bytes_value.size()))));
    }
    for (;;) {
        const auto result_value = connection_.feed(bytes_value);
        if (result_value == http2_feed_status::protocol_failure) {
            base_services_.set_connection_close_reason(connection_close_reason::protocol_error);
        }
        drain_events();
        if (result_value != http2_feed_status::events_pending) {
            return result_value;
        }
    }
}

task<void> http2_sans_io_session_engine::finish() {
    lifecycle_.begin_stopping();
    wake_writer();
    while (active_handler_tasks_ != 0) {
        co_await handler_finished_.wait();
    }
    wake_writer();
    while (lifecycle_.writer_join_pending()) {
        co_await writer_finished_.wait();
    }
    lifecycle_.rethrow_writer_failure();
}

task<http_connection_close> run_http2_sans_io_session(inbound_socket_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    return run_http2_sans_io_session_impl(stream, stream.lowest_layer(), routes_value, std::move(session_value), initial_bytes);
}

task<http_connection_close> run_http2_sans_io_session(server_tls_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    return run_http2_sans_io_session_impl(stream, stream.lowest_layer(), routes_value, std::move(session_value), initial_bytes);
}

template <typename stream_type>
task<http_connection_close> worker_connections::run_http2(stream_type& stream, tcp_socket_type& socket, connection_context_services services) {
    connection_scanner::entry scanner_entry;
    connection_scanner::guard scanner_guard(scanner_, scanner_entry, connection_transport::tcp(socket));
    co_return co_await run_http2_sans_io_session(stream, routes_, http2_sans_io_session_context(std::move(services), options_, scanner_entry));
}

template task<http_connection_close> worker_connections::run_http2<inbound_socket_stream>(inbound_socket_stream&, tcp_socket_type&, connection_context_services);
template task<http_connection_close> worker_connections::run_http2<server_tls_stream>(server_tls_stream&, tcp_socket_type&, connection_context_services);

}  // namespace ruvia::detail

#endif
