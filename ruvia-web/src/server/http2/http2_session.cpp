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

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>

#include "context/context_access.h"
#include "context/response_coding_policy.h"
#include "file/response_file.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"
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

}  // namespace

template <typename stream_type>
task<void> http2_sans_io_session_engine::write_loop(stream_type& stream) {
    try {
        std::string write_scratch;
        for (;;) {
            while (connection_.wants_write()) {
                take_output(write_scratch);
                // The read phase is independent of a stalled TCP/TLS write.
                const connection_scanner::entry::write_scope write_stall_clock(session_.scanner_entry_);
                const auto progress = [this, &write_scratch](std::size_t written) noexcept {
                    note_output_progress(write_scratch, written);
                };
                const auto result = co_await connection_gather_write(stream, std::array<asio::const_buffer, 1>{asio::buffer(write_scratch)}, progress);
                if (result.error_) {
                    write_failed_ = true;
                    terminate(result.error_);
                    co_return;
                }
                output_budget_.reconcile(connection_, true);
                finish_drain_if_ready();
                http_clear_string_retaining_small(write_scratch, http2_data_output_credit_slots * http2_data_output_credit_bytes + 4096);
            }
            // A handler retiring after EOF can still queue RST_STREAM or
            // return receive credit. It wakes the writer after erasing itself.
            if (session_.terminated() && stream_runtimes_.empty()) {
                co_return;
            }
            co_await write_signal_.wait();
        }
    } catch (...) {
        // Wake a suspended reader now; join() carries the failure to it.
        terminate(std::make_error_code(std::errc::operation_canceled));
        throw;
    }
}

template <typename stream_type>
task<http_connection_close> http2_sans_io_session_engine::run(stream_type& stream, const route_table& routes, http2_sans_io_session_context context_value, std::string_view initial_bytes) {
    http2_sans_io_session_engine engine(stream.lowest_layer(), routes, context_value);
    const adopted_prefix_account_scope prefix_scope(stream, engine.session_.inbound_buffers_);
    auto& tasks = engine.session_.tasks_;
    tasks.spawn(engine.write_loop(stream));

    std::error_code reader_terminal_error;
    std::exception_ptr reader_failure;
    try {
        if (!initial_bytes.empty() && !engine.session_.terminated()) {
            (void)engine.feed_read(initial_bytes);
        } else {
            engine.drain_events();
        }
        engine.wake_writer();

        std::array<char, 16384> read_buffer;
        while (!engine.connection_.connection_error() && !engine.session_.terminated()) {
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
            if (engine.session_.terminated()) {
                break;
            }
            const auto result = engine.feed_read(std::string_view(read_buffer.data(), bytes_read));
            engine.wake_writer();
            if (result == http2_feed_status::protocol_failure) {
                reader_terminal_error = std::make_error_code(std::errc::protocol_error);
                break;
            }
        }
    } catch (...) {
        reader_failure = std::current_exception();
        reader_terminal_error = std::make_error_code(std::errc::operation_canceled);
    }

    if (!reader_terminal_error) {
        reader_terminal_error = engine.connection_.connection_error() ? std::make_error_code(std::errc::protocol_error) : std::make_error_code(std::errc::connection_aborted);
    }
    engine.terminate(reader_terminal_error);
    try {
        co_await tasks.join();
    } catch (...) {
        if (!reader_failure) {
            throw;
        }
    }
    if (reader_failure) {
        std::rethrow_exception(reader_failure);
    }
    // A failed write leaves nothing to end gracefully. A clean peer end (FIN,
    // or TLS close_notify) earns this side's final GOAWAY and close alert. A
    // completed drain (request limit, or a timeout's drain at its
    // bound) or a connection error ended the session with GOAWAY while peer
    // frames may still arrive: close lingering (RFC 9113 §9.1, RFC 9112 §9.6).
    // Transport errors close at once, and so does a stopping worker, whatever
    // this mode.
    if (engine.write_failed_) {
        co_return http_connection_close::abort;
    }
    if (reader_terminal_error == asio::error::eof) {
        co_return http_connection_close::notify;
    }
    co_return engine.drain_finished_ || engine.connection_.connection_error() ? http_connection_close::linger : http_connection_close::abort;
}

http2_sans_io_session_engine::http2_sans_io_session_engine(asio::ip::tcp::socket& socket, const route_table& routes, const http2_sans_io_session_context& context_value) :
    socket_(socket),
    session_(context_value.services().worker(), routes, context_value.options(), context_value.scanner_entry(), static_cast<bool>(context_value.services().request_stream())),
    base_services_(context_value.services().with_inbound_buffers(session_.inbound_buffers_)),
    connection_(ruvia::http2_connection::server({
        .settings_ = {.request_target_policy_ = session_.options_.server_.request_target_policy_},
        .observers_ = {.frame_observer_ = session_.options_.http2_frame_ ? +[](void* target, const http2_frame_metadata& metadata) noexcept {
                           auto& self = *static_cast<http2_sans_io_session_engine*>(target);
                           self.session_.options_.http2_frame_(server_observation_access::http2_frame(self.base_services_.get_connection_info().connection_id(), metadata));
                       } : nullptr, .header_observer_ = session_.options_.http2_headers_ ? +[](void* target, const http2_header_metadata& metadata) noexcept {
                           auto& self = *static_cast<http2_sans_io_session_engine*>(target);
                           self.session_.options_.http2_headers_(server_observation_access::http2_headers(self.base_services_.get_connection_info().connection_id(), metadata));
                       } : nullptr, .context_ = this},
    })),
    write_signal_(base_services_.worker()),
    output_budget_(base_services_.worker()),
    buffered_response_writer_(*this, connection_, stream_runtimes_, write_signal_, output_budget_, response_file_io{.worker_ = base_services_.worker(), .stop_ = base_services_.stop_token(), .timeout_ = session_.options_.server_.write_timeout_}) {
    // A plaintext handoff reuses the HTTP/1 scanner entry. It now tracks a
    // multiplexed session, not an unadmitted HTTP/1 request-head read.
    base_services_.bind_routes(routes);
    http_multiplex_progress_access::observe_retired_resets(connection_, [](void* target, http_stream_id stream_id) noexcept {
        static_cast<http2_data_output_budget*>(target)->reset_pending_write(stream_id);
    }, &output_budget_);
    session_.scanner_entry_.bind_lifecycle(base_services_.connection_lifecycle_value());
    set_inactivity_phase();
    session_.scanner_entry_.register_periodic_check(scanner_checks_, this, [](void* target, std::int64_t now_ms) noexcept {
        static_cast<http2_sans_io_session_engine*>(target)->expire_stream_deadlines(now_ms);
    }, [](void* target) noexcept {
        static_cast<http2_sans_io_session_engine*>(target)->request_drain();
    });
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
    if (!run_http2_protocol_no_throw(*this, session_.options_, base_services_.remote_address(), [this] {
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
        base_services_.worker(),
        session_.terminated(),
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
        return run_http2_protocol_no_throw(*this, session_.options_, base_services_.remote_address(), [this] {
            (void)connection_.finish_drain();
        });
    };
    const auto wake = [this]() noexcept {
        wake_writer();
    };
    const auto finish = [this]() noexcept {
        finish_drain_if_ready();
    };
    drain_timer_.finish_expired_drain(true, session_.terminated(), finish_protocol, wake, finish);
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
    drain_timer_.finish_if_ready(!drain_finished_ && connection_.drain_final() && !output_budget_.socket_write_in_flight(), stream_runtimes_.empty() && !connection_.wants_write(), on_clean, on_timeout);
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
        session_.options_.connection_failure_.invoke(base_services_.remote_address(), std::current_exception());
        return;
    }
    wake_writer();
}

void http2_sans_io_session_engine::set_inactivity_phase() noexcept {
    update_multiplexed_inactivity_phase(inactivity_phase_, session_.scanner_entry_, {
                                                                                        .peer_settings_received_ = connection_.peer_settings().has_value(),
                                                                                        .header_block_in_progress_ = connection_.header_block_in_progress(),
                                                                                        .stream_active_ = !stream_runtimes_.empty(),
                                                                                        .tunnel_active_ = session_.tunnel_streams_ != 0,
                                                                                    });
}

void http2_sans_io_session_engine::expire_stream_deadlines(std::int64_t now_ms) noexcept {
    expire_multiplexed_stream_deadlines(stream_runtimes_, now_ms, [this](http_stream_id stream_id) noexcept {
        reset_stream_no_throw(stream_id, http2_error_code::cancel);
    });
}

void http2_sans_io_session_engine::wake_writer() noexcept {
    if (connection_.wants_write() || (session_.terminated() && stream_runtimes_.empty())) {
        write_signal_.notify();
    }
}

void http2_sans_io_session_engine::terminate(std::error_code error) noexcept {
    if (!session_.terminate(error)) {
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
    (void)run_http2_protocol_no_throw(*this, session_.options_, base_services_.remote_address(), [this, stream_id, error, runtime] {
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

bool http2_sans_io_session_engine::push_request(const http2_sans_io_stream_runtime& parent, http_request_head_view request) {
    if (parent.push_parent() != 0 || session_.terminated()) {
        return false;
    }
    const auto original = parent.head().request_view();
    if (!http_ascii_equals_ignore_case(original.scheme_, request.scheme_) || !http_authorities_equal(borrowed_text(original.authority_), request.authority_.value_or(borrowed_text()), http_ascii_equals_ignore_case(original.scheme_, "https") ? 443 : 80)) {
        throw std::invalid_argument("push request must use its associated request origin");
    }
    auto promised = connection_.submit_push_request(parent.id(), request);
    if (!promised) {
        if (promised.error() == http2_push_submit_error::invalid_request) {
            throw std::invalid_argument("invalid HTTP/2 push request");
        }
        return false;
    }
    const auto id = promised->stream_id();
    try {
        if (!open_stream(std::move(*promised), parent.id())) {
            return false;
        }
    } catch (...) {
        // The promise is already on the wire even if table insertion failed.
        reset_stream_no_throw(id, http2_error_code::cancel);
        throw;
    }
    has_pushed_streams_ = true;
    wake_writer();
    return true;
}

struct http2_sans_io_session_engine::dispatch_adapter final {
    using body_reader_type = http2_sans_io_request_body_reader;
    using response_sink_type = http2_sans_io_response_stream_sink;
    using tunnel_transport_type = http2_sans_io_tunnel_transport;
    using error_type = http2_error_code;
    static constexpr auto cancel_code = error_type::cancel;

    http2_sans_io_session_engine& engine_;
    http2_sans_io_stream_runtime& stream_;

    [[nodiscard]] http2_connection& codec() const noexcept {
        return engine_.connection_;
    }
    [[nodiscard]] http2_buffered_response_writer& writer() const noexcept {
        return engine_.buffered_response_writer_;
    }
    void emplace_body_reader(std::optional<body_reader_binding<body_reader_type>>& storage, http_interim_response_output* continue_output) const {
        storage.emplace(engine_.base_services_.worker(), codec(), stream_.id(), stream_, *stream_.signal(), engine_.write_signal_, continue_output);
    }
    void emplace_response_sink(std::optional<response_sink_type>& storage, http_known_method method, worker_codecs& codecs, http_response_coding_selection coding, const compression_config* compression) const {
        storage.emplace(codec(), stream_.id(), stream_, engine_.write_signal_, *stream_.signal(), engine_.output_budget_, writer(), method, codecs, coding, compression);
    }
    [[nodiscard]] tunnel_transport_type make_tunnel_transport() const {
        return tunnel_transport_type(engine_, codec(), stream_.id(), stream_.body_queue(), *stream_.signal(), engine_.write_signal_, engine_.output_budget_);
    }
    static bool submit_push(void* raw, http_request_head_view request) {
        auto& target = *static_cast<dispatch_adapter*>(raw);
        return target.engine_.push_request(target.stream_, request);
    }
    static bool advertise_service(void* raw, std::string_view value) {
        auto& target = *static_cast<dispatch_adapter*>(raw);
        const auto notify = [&target]() noexcept {
            target.engine_.wake_writer();
        };
        return finish_multiplexed_advertisement_submit(target.codec().submit_alternative_service_advertisement(target.stream_.id(), {}, value), "HTTP/2 ALTSVC advertisement rejected", notify);
    }
    void reset_stream(error_type code) const noexcept {
        engine_.reset_stream_no_throw(stream_.id(), code);
    }
    [[nodiscard]] bool stream_aborted() const noexcept {
        return codec().stream_aborted(stream_.id());
    }
    void finish() const noexcept {
        engine_.finish_stream_handler(stream_);
    }
};

bool http2_sans_io_session_engine::open_stream(http_stream_request_head_event&& head, http_stream_id push_parent) {
    const auto id = head.stream_id();
    auto [stream, inserted] = stream_runtimes_.try_emplace(id, std::move(head), session_, push_parent);
    if (!inserted) {
        reset_stream_no_throw(id, http2_error_code::internal_error);
        return false;
    }
    set_inactivity_phase();
    if (!session_.dispatch(dispatch_adapter{*this, *stream}, base_services_)) {
        reset_stream_no_throw(id, push_parent ? http2_error_code::cancel : http2_error_code::internal_error);
        stream_runtimes_.erase(id);
        set_inactivity_phase();
        finish_drain_if_ready();
        return false;
    }
    return true;
}

void http2_sans_io_session_engine::finish_stream_handler(http2_sans_io_stream_runtime& stream) noexcept {
    const auto id = stream.id();
    if (!connection_.stream_aborted(id)) {
        // RFC 9113 §8.1: END_STREAM on the response permits NO_ERROR on
        // the still-open request half. An unfinished response is cancelled.
        reset_stream_no_throw(id, stream.response_ended() ? http2_error_code::no_error : http2_error_code::cancel);
    } else {
        output_budget_.release_and_reconcile(id, connection_);
    }
    stream_runtimes_.erase(id);
    set_inactivity_phase();
    finish_drain_if_ready();
    wake_writer();
}

void http2_sans_io_session_engine::on_message_head(http_stream_request_head_event& message_head) {
    base_services_.note_connection_request();
    if (session_.note_request_head() && !connection_.draining()) {
        begin_drain();
    }
    (void)open_stream(std::move(message_head));
}

void http2_sans_io_session_engine::on_stream_closed(const http_stream_closed_event& stream_closed) noexcept {
    const auto stream_id = stream_closed.stream_id();
    if (has_pushed_streams_) {
        stream_runtimes_.for_each([this, stream_id](http2_sans_io_stream_runtime& child_value) {
            if (child_value.push_parent() == stream_id) {
                reset_stream_no_throw(child_value.id(), http2_error_code::cancel);
            }
        });
    }
    output_budget_.release_and_reconcile(stream_id, connection_);
    if (auto* stream = stream_runtimes_.find(stream_id)) {
        if (connection_.stream_aborted(stream_id)) {
            stream->discard_unread_body();
            output_budget_.wake();
            stream->signal()->stop();
        } else {
            stream->signal()->wake();
        }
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
            const auto wake = [this]() noexcept {
                wake_writer();
            };
            if (!receive_multiplexed_data(stream_runtimes_.find(data->stream_id()), *data, wake)) {
                reset_stream_no_throw(data->stream_id(), http2_error_code::cancel);
            }
        } else if (const auto* end = event->tunnel_end()) {
            if (auto* stream = stream_runtimes_.find(end->stream_id())) {
                stream->mark_request_ended();
            }
        } else if (auto* message_end = event->message_end()) {
            if (auto* stream = stream_runtimes_.find(message_end->stream_id()); stream && !stream->receive_message_end(*message_end)) {
                reset_stream_no_throw(stream->id(), http2_error_code::internal_error);
            }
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

http2_feed_status http2_sans_io_session_engine::feed_read(std::string_view bytes_value) {
    if (const auto observer = session_.options_.http2_input_) {
        observer(server_observation_access::http2_input(base_services_.get_connection_info().connection_id(), std::as_bytes(std::span(bytes_value.data(), bytes_value.size()))));
    }
    for (;;) {
        const bool initial = !connection_.peer_settings() || connection_.header_block_in_progress();
        const auto progress = connection_.received_stream_progress();
        const auto result = connection_.feed(bytes_value);
        if (result == http2_feed_status::events_pending) {
            // The codec consumed no input. Drain the older batch first.
            drain_events();
            continue;
        }
        if (result == http2_feed_status::protocol_failure) {
            base_services_.set_connection_close_reason(connection_close_reason::protocol_error);
        } else if (initial || connection_.received_stream_progress() != progress) {
            // Head and DATA events must see this read's timestamp. Control
            // traffic alone cannot keep an idle connection alive.
            session_.scanner_entry_.touch();
        }
        drain_events();
        return result;
    }
}

task<http_connection_close> run_http2_sans_io_session(inbound_socket_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    return http2_sans_io_session_engine::run(stream, routes_value, std::move(session_value), initial_bytes);
}

task<http_connection_close> run_http2_sans_io_session(server_tls_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    return http2_sans_io_session_engine::run(stream, routes_value, std::move(session_value), initial_bytes);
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
