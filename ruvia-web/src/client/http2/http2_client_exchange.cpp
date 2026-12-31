#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_multiplexed.h"
#include "client/exchange/http_client_multiplexed_upload.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http2/http2_client_session.h"
#include "client/http2/http2_client_stream.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "transport/tcp/client_tcp_transport.h"
#include "transport/tls/client_tls.h"

#ifdef RUVIA_ENABLE_HTTP2
namespace ruvia::detail {
namespace {

[[nodiscard]] bool waiting_for_http2_capacity(http_submit_status status) noexcept {
    return status == http_submit_status::peer_stream_limit_reached || status == http_submit_status::local_stream_capacity_reached;
}

}  // namespace

std::optional<timeout_duration> http_client_connection::http2_write_timeout() noexcept {
    if (http2_streams_.empty()) {
        return pool_.config().write_timeout_;
    }
    std::optional<timeout_duration> maximum;
    bool unlimited = false;
    http2_streams_.for_each([&maximum, &unlimited](const http2_client_stream& stream) noexcept {
        const auto bound = stream.deadlines_.timeouts().write_;
        if (!bound) {
            unlimited = true;
        } else if (!maximum || maximum->value() < bound->value()) {
            maximum = bound;
        }
    });
    return unlimited ? std::nullopt : maximum;
}

http2_client_stream::http2_client_stream(http_client_connection& connection, http_client_response_state& response, const client_exchange_deadline_tracker& deadlines, std::optional<http_stream_id> promised) :
    multiplexed_client_stream(response, deadlines),
    connection_(connection) {
    connection_generation_ = connection.generation_;
    if (promised) {
        begin_exchange(connection.http2_.input_reads(), true);
    } else {
        schedule();
    }
    connection.http2_streams_.attach(*this, promised);
    connection.end_idle();
}

http2_client_stream::~http2_client_stream() {
    const auto* output = response_.output();
    const bool both_halves_closed = done_ && !failed() && (output ? output->ended_ : !request_body_pending_);
    if (!retry_ && !both_halves_closed) {
        const bool response_kept = done_ && !failed() && !response_.flags_.abandoned_;
        reset(response_kept ? http2_error_code::no_error : http2_error_code::cancel);
    }
    connection_.http2_streams_.detach(*this);
    auto& session = connection_.http2_;
    session.state_signal().notify();
    if (connection_.http2_streams_.empty()) {
        if (session.draining() && session.running()) {
            connection_.close_http2_session();
        } else if (response_.push()) {
            // Server push has no pool use guard and may outlive its parent.
            connection_.on_idle_if_unused();
        }
    }
}

bool http2_client_stream::exchange_complete() const noexcept {
    if (response_.informational_active()) {
        return false;
    }
    if (response_.tunnel_receive_ended() && response_.tunnel()->output_.ended_) {
        return true;
    }
    if (!done_) {
        return false;
    }
    if (const auto* output = response_.output()) {
        return output->ended_ || output->stopped_;
    }
    return !request_body_pending_;
}

void http2_client_stream::wake() noexcept {
    signal_.notify();
    connection_.http2_.state_signal().notify();
    if (!id_) {
        connection_.http2_.capacity_signal().notify();
    }
}

void http2_client_stream::wake_writer() noexcept {
    connection_.http2_.wake_writer();
}

void http2_client_stream::reset(http2_error_code error) noexcept {
    if (id_ && !std::exchange(reset_requested_, true)) {
        connection_.http2_.submit_reset(*id_, error);
    }
}

void http2_client_stream::fail(std::exception_ptr failure, client_stream_failure) noexcept {
    if (failed()) {
        return;
    }
    failure_ = std::move(failure);
    response_.request_informational_stop();
    reset();
    wake();
}

void http2_client_stream::timeout() noexcept {
    cancel(client_abort_reason::timeout);
}

void http2_client_stream::abandon(bool malformed) noexcept {
    cancel(client_abort_reason::cancelled, malformed ? http2_error_code::protocol_error : http2_error_code::cancel);
}

void http2_client_stream::cancel(client_abort_reason reason, http2_error_code error) noexcept {
    if (exchange_complete() || failed() || (retry_ && !response_.informational_active())) {
        return;
    }
    error_ = http_client_abort_error(reason);
    response_.request_informational_stop();
    auto& session = connection_.http2_;
    if (reason == client_abort_reason::timeout && session.running() && peer_stalled(session.input_reads())) {
        session.fail({.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::timed_out)});
    } else {
        reset(error);
    }
    wake();
}

void http2_client_stream::receive(const http_stream_closed_event<http2_error_code>& event) {
    if (retry_) {
        return;
    }
    const auto error = event.error();
    if (done_) {
        if (auto* output = response_.output()) {
            output->stop();
        }
    } else if (event.source() == http_stream_close_source::peer && error == http2_error_code::http11_required && !response_.flags_.head_ready_ && response_.push() == nullptr) {
        retry_ = client_attempt_status::http11_required;
    } else if (websocket_ && response_.tunnel_receive_ended() && event.source() == http_stream_close_source::peer && error == http2_error_code::no_error) {
        complete_websocket();
    } else if (!response_.tunnel_receive_ended() || !response_.tunnel()->output_.end_requested_ || error != http2_error_code::no_error) {
        error_ = make_error_code(http_client_errc::protocol_error);
    }
}

void http2_client_stream::receive(const http_stream_request_unprocessed_event&) noexcept {
    if (response_.push()) {
        error_ = make_error_code(http_client_errc::protocol_error);
    } else if (!done_) {
        retry_ = connection_.http2_unprocessed_;
    }
}

void http_client_connection::on_http2_event(http2_event& event) {
    if (dispatch_client_response(http2_streams_.active_, event)) {
        return;
    }
    if (auto* origins = event.origin_advertisement()) {
        pool_.advertisements().retain(index_, http_protocol_version::http2, std::move(*origins));
    } else if (const auto* service = event.alternative_service_advertisement()) {
        pool_.advertisements().retain(index_, *service);
        if (service->stream_id_ != 0) {
            if (auto* stream = http2_streams_.active_.find(service->stream_id_); stream && stream->origin_target_) {
                if (const auto* request = stream->response_.exchange_control()->request_) {
                    const http_header_view field("alt-svc", service->field_value_);
                    pool_.observe_alt_svc(request->route(), std::span<const http_header_view>(&field, 1));
                }
            }
        } else if (alias_route() && service->origin_.size() > 8 && http_ascii_equals_ignore_case(std::string_view(service->origin_).substr(0, 8), "https://") && http_authorities_equal(borrowed_text(std::string_view(service->origin_).substr(8)), borrowed_text(std::string_view(pool_.config().authority_)), 443)) {
            const http_header_view field("alt-svc", service->field_value_);
            pool_.observe_alt_svc(http_client_route{.origin_ = pool_.config().origin(), .authority_ = pool_.config().authority_, .dial_host_ = pool_.config().dial_host_, .dial_port_ = pool_.config().dial_port_, .server_name_ = pool_.config().tls_.tls_host(pool_.config().host_), .alias_origin_ = true, .alias_transport_ = true, .versions_ = pool_.config().versions_}, std::span<const http_header_view>(&field, 1));
        }
    } else if (auto* push = event.push_promise()) {
        pool_.accept_http2_push(*this, std::move(*push));
    } else if (const auto* goaway = event.goaway()) {
        if (goaway->error() == http2_error_code::http11_required) {
            http2_unprocessed_ = client_attempt_status::unprocessed_http11;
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
    http2_streams_.for_each([this, &transport, &failure, stream_error](http2_client_stream& stream) noexcept {
        stream.response_.request_informational_stop();
        if (transport.status_ == client_transport_status::eof && failure == nullptr && !stream.failed() && !stream.retry_ && stream.tunnel_end_submitted_ && http2_.output_flushed() && stream.response_.tunnel_receive_ended()) {
            stream.response_.tunnel()->output_.finish();
            stream.done_ = true;
        }
        if (!stream.exchange_complete() && !stream.failed() && !stream.retry_) {
            if (failure) {
                stream.failure_ = failure;
            } else {
                stream.error_ = stream_error;
                if (stream_error == http_client_errc::io_error) {
                    stream.connection_lost_ = true;
                    if (stream.id_) {
                        stream.response_.attempt().response_started_ = http_multiplex_progress_access::receiving_headers(http2_.connection(), *stream.id_);
                    }
                }
            }
        }
        stream.signal_.notify();
    });
}

void http2_client_stream::reprioritize(http_priority priority) {
    auto& session = connection_.http2_;
    if (connection_.generation_ != connection_generation_ || !session.has_connection() || !session.running() || session.failed() || failed()) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/2 response connection is retired");
    }
    const auto status = session.connection().submit_priority_update(*id_, {.urgency_ = priority.urgency_, .incremental_ = priority.incremental_});
    if (status != http_submit_status::accepted) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/2 priority update rejected");
    }
    session.wake_writer();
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

http_submit_status http_client_connection::submit_http2_head(const http_client_request_storage& request, http2_client_stream& stream, std::optional<pending_http2_head>& pending) {
    const auto submit = [&](const http_request_head_view& head) {
        auto& connection = http2_.connection();
        const auto submitted = stream.websocket_
            ? connection.submit_websocket_request_head(stream.websocket_->negotiation_, head.scheme_, *head.authority_, head.target_, head.headers_, head.field_source_)
            : connection.submit_request_head(head);
        if (!submitted) {
            return submitted.error();
        }
        stream.response_.flags_.request_written_ = true;
        http2_streams_.assign(stream, *submitted);
        return http_submit_status::accepted;
    };
    if (pending) {
        return submit(pending->head_);
    }
    client_prepared_request_scratch scratch;
    const auto* upload = stream.response_.upload();
    const auto head = pool_.policy().prepare_request(request, upload ? &upload->config_ : nullptr, scratch);
    const auto status = submit(head);
    if (waiting_for_http2_capacity(status)) {
        pending.emplace(head, std::move(scratch));
    }
    return status;
}

task<client_attempt_result> http_client_connection::execute_http2(const client_request_execution& execution) {
    const auto& request = execution.request_;
    auto& state_value = execution.response_;
    http2_client_stream stream(*this, state_value, execution.deadlines_);
    const auto cancel_stream = [&stream]() noexcept {
        stream.cancel(client_abort_reason::cancelled);
    };
    http_client_response_cancellation cancellation(state_value, cancel_stream);
    cancellation.arm(execution.stop_);

    {
        std::optional<pending_http2_head> pending;
        while (!stream.failed()) {
            if (stream.deadlines_.expired()) {
                stream.error_ = std::make_error_code(std::errc::timed_out);
                break;
            }
            const auto status = http2_.draining() ? http_submit_status::closed : submit_http2_head(request, stream, pending);
            if (waiting_for_http2_capacity(status)) {
                co_await http2_.capacity_signal().wait();
                continue;
            }
            if (status == http_submit_status::peer_capability_unavailable) {
                co_return client_attempt_status::extended_connect_unavailable;
            }
            if (status == http_submit_status::closed) {
                stream.retry_ = http2_unprocessed_;
                http2_.mark_draining();
            } else if (status != http_submit_status::accepted) {
                stream.error_ = make_error_code(http_client_errc::invalid_request);
            }
            break;
        }
    }

    if (stream.id_) {
#ifdef RUVIA_ENABLE_HTTP3
        state_value.note_alt_svc_request_start();
#endif
        capture_connection_info(state_value, http2_session_requests_++ != 0);
        stream.begin_exchange(http2_.input_reads());
        if (request.has_body() && !request.body().empty()) {
            stream.request_body_pending_ = true;
            (void)co_await stream.send_body(request.body(), http_stream_end::end_stream);
            stream.request_body_pending_ = false;
            state_value.exchange_control()->finish_body_write();
        } else {
            stream.begin_write();
            http2_.wake_writer();
            co_await http2_.wait_output_flushed(stream);
            stream.end_write();
        }
        if (!state_value.flags_.head_ready_) {
            stream.read_progress();
        }
    }

    if (state_value.output() && stream.id_ && !stream.failed() && !stream.retry_) {
        co_await run_multiplexed_client_upload(stream, http2_.state_signal());
    }
    while (stream.pending()) {
        if (state_value.tunnel_receive_ended() && state_value.tunnel()->output_.ended_ && !state_value.informational_active()) {
            stream.done_ = true;
            break;
        }
        co_await stream.signal_.wait();
    }
    if (stream.failure_) {
        std::rethrow_exception(stream.failure_);
    }
    if (stream.connection_lost_) {
        if (!stream.id_) {
            co_return http2_unprocessed_;
        }
        co_return client_connection_loss{};
    }
    if (stream.error_) {
        throw client_failure_exception(*stream.error_, http_client_error_message(*stream.error_));
    }
    co_return stream.retry_.value_or(client_attempt_status::complete);
}

bool http2_client_stream::release_content() noexcept {
    return connection_.http2_.connection().release_request_content(*id_) != http_request_content_release_status::closed;
}

task<bool> http2_client_stream::send_body(std::string_view bytes, http_stream_end end) {
    const auto* output = http_stream_ends(end) ? nullptr : response_.output();
    begin_write();
    const auto status = co_await connection_.http2_.send_data(*this, bytes, end, http2_default_max_frame_size, output);
    end_write();
    if (status == http2_client_data_status::rejected && (output || !done_)) {
        error_ = output ? make_error_code(http_client_errc::invalid_request) : make_error_code(http_client_errc::protocol_error);
        reset();
    }
    co_return status == http2_client_data_status::submitted && !http2_stream_write_stopped(*this, output);
}

task<bool> http2_client_stream::finish_upload() {
    const auto* output = response_.output();
    begin_write();
    http2_client_data_status finished{};
    if (const auto* upload = response_.upload()) {
        finished = co_await connection_.http2_.finish_request(*this, upload->trailers_, output);
    } else {
        finished = co_await connection_.http2_.send_data(*this, {}, http_stream_end::end_stream, 0, output, &tunnel_end_submitted_);
    }
    end_write();
    if (finished == http2_client_data_status::rejected) {
        error_ = make_error_code(http_client_errc::invalid_request);
        reset();
        co_return false;
    }
    co_return finished == http2_client_data_status::submitted && !http2_stream_write_stopped(*this, output);
}

}  // namespace ruvia::detail
#endif
