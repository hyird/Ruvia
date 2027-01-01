#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context_response.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/value_or_task.h"
#include "ruvia/worker_ref.h"
#include "transport/inbound_buffer.h"

namespace ruvia {

class context;
class http_request_trailers;

namespace detail {

class http_field_snapshot;
class http_response_tail;
struct http_server_options;
class response_stream_state;
class route_table;

// One address-stable output lane per request. Public heads and writers only
// carry revocable handles; the sink owns the authoritative protocol state.
class response_stream_channel final {
public:
    using send_type = task<void> (*)(void*, http_response&, http_buffered_response_write_plan);
    using commit_type = task<void> (*)(void*);
    using write_type = task<void> (*)(void*, std::string_view, const shared_bytes*);
    using writev_type = task<void> (*)(void*, std::span<const outbound_bytes>);
    using writable_type = task<std::size_t> (*)(void*);
    using file_write_type = task<std::size_t> (*)(void*, int, std::uint64_t, std::size_t);
    using end_type = task<void> (*)(void*, detail::http_field_snapshot&&);
    using sleep_type = task<sleep_status> (*)(void*, timeout_duration, const stop_token&);
    using bind_context_type = void (*)(void*, context*);
    using release_context_type = void (*)(void*) noexcept;
    using aborted_type = bool (*)(void*) noexcept;

    response_stream_channel(const worker_ref& worker_value, void* target, const http_response_tail& tail, const http_server_options& options, const route_table& routes, send_type send, commit_type commit, write_type write, writev_type writev, writable_type writable, end_type end, sleep_type sleep, bind_context_type bind_context, release_context_type release_context, const response_stream_state& state, aborted_type aborted, file_write_type file_write) noexcept :
        target_(target),
        tail_(tail),
        options_(options),
        routes_(routes),
        send_(send),
        commit_(commit),
        write_(write),
        writev_(writev),
        writable_(writable),
        end_(end),
        sleep_(sleep),
        bind_context_(bind_context),
        release_context_(release_context),
        state_(state),
        aborted_(aborted),
        file_write_(file_write),
        worker_(worker_value),
        operation_scope_(worker_value) {}

    [[nodiscard]] bool committed() const noexcept;
    void require_unselected() const;
    [[nodiscard]] bool aborted() const noexcept {
        return aborted_(target_);
    }
    enum class policy_state { pending,
        applied };
    [[nodiscard]] task<response_send_result> send(value_or_task<http_response> source, operation_options operation, policy_state policy = policy_state::pending);
    template <typename writer_type>
    [[nodiscard]] task<std::optional<writer_type>> commit(operation_options operation, function_ref<void()> prepare = {});
    [[nodiscard]] task<void> write(outbound_bytes&& chunk, operation_options operation);
    [[nodiscard]] task<void> writev(std::vector<outbound_bytes>&& chunks, operation_options operation);
    [[nodiscard]] task<http_io_buffer> write_reusable(http_io_buffer&& buffer, operation_options operation);
    [[nodiscard]] task<std::size_t> wait_writable(operation_options operation);
    [[nodiscard]] task<std::size_t> write_file_some(int fd, std::uint64_t offset, std::size_t length, operation_options operation);
    [[nodiscard]] response_send_progress send_progress() const noexcept;
    [[nodiscard]] task<sleep_status> sleep(timeout_duration duration, stop_token stop);
    enum class finish_from { head,
        body_or_dispatch };
    [[nodiscard]] task<void> finish(borrowed_response_headers trailers = {}, operation_options operation = {}, finish_from origin = finish_from::body_or_dispatch);

private:
    friend struct streaming_access;
    friend class response_stream_handle;
    // The context's stop token travels with the binding so sleep() observes
    // worker shutdown, the client leaving, and explicit subrequest cancellation.
    // An interrupted output operation resets the request through the context.
    void bind_context(context& context_value, stop_token stop_token_value) {
        stop_token_ = std::move(stop_token_value);
        bind_context_(target_, &context_value);
        context_ = &context_value;
    }

    void release_context() noexcept {
        operation_scope_.close();
        release_context_(target_);
        context_ = nullptr;
    }

    template <typename start_type>
    [[nodiscard]] auto run_interrupted_write_lane(operation_options operation, const char* operation_name, start_type start) -> decltype(start());

    void* target_;
    const http_response_tail& tail_;
    const http_server_options& options_;
    const route_table& routes_;
    send_type send_;
    commit_type commit_;
    write_type write_;
    writev_type writev_;
    writable_type writable_;
    end_type end_;
    sleep_type sleep_;
    bind_context_type bind_context_;
    release_context_type release_context_;
    const response_stream_state& state_;
    aborted_type aborted_;
    file_write_type file_write_;
    stop_token stop_token_;
    const worker_ref& worker_;
    context* context_{nullptr};
    bool output_active_{false};
    ::ruvia::capability_scope operation_scope_;
};

// The HTTP client forwards through the same byte-writer commit specialization.
extern template task<std::optional<response_stream_writer>> response_stream_channel::commit<response_stream_writer>(operation_options, function_ref<void()>);

struct streaming_access final {
    [[nodiscard]] static body_reader make_body_reader(const worker_ref& worker_value, void* target, body_reader::read_type::invoke_type read) noexcept {
        return body_reader(worker_value, target, read);
    }

    [[nodiscard]] static response_stream_channel& channel(response_stream_writer& writer) {
        return writer.handle_.channel();
    }

    [[nodiscard]] static bool& output_lane(response_stream_channel& writer) noexcept {
        return writer.output_active_;
    }

    [[nodiscard]] static ::ruvia::capability_scope& capability_scope(response_stream_channel& writer) noexcept {
        return writer.operation_scope_;
    }

    // The internal consumer pins immutable bytes until the awaited write finishes.
    // Public write() still takes an owning snapshot before returning its cold task.
    [[nodiscard]] static task<void> write_borrowed(response_stream_channel& writer, borrowed_text chunk, operation_options operation);

    static void abort_committed(response_stream_channel& writer) noexcept;

    static void bind_context(response_stream_channel& writer, context& context_value, stop_token stop_token_value) {
        writer.bind_context(context_value, std::move(stop_token_value));
    }

    static void release_context(response_stream_channel& writer) noexcept {
        writer.release_context();
    }
};

// Borrows the request's connection.
class http_push_output final {
public:
    using submit_type = bool (*)(void*, http_request_head_view);
    http_push_output(void* target, submit_type submit) noexcept :
        target_(target),
        submit_(submit) {}
    // Header-list bounds are enforced by the HTTP/2 submit path.
    [[nodiscard]] bool push(http_request_head_view request) {
        return submit_(target_, request);
    }

private:
    void* target_;
    submit_type submit_;
};

// Request-scoped typed access to the owning connection's advertisement lane.
class http_connection_advertisement_output final {
public:
    using origins_type = bool (*)(void*, std::span<const std::string_view>);
    using alternative_service_type = bool (*)(void*, std::string_view);
    http_connection_advertisement_output(void* target, origins_type origins, alternative_service_type service) noexcept :
        target_(target),
        origins_(origins),
        service_(service) {}
    [[nodiscard]] bool advertise_origins(std::span<const std::string_view> origins);
    [[nodiscard]] bool advertise_alternative_service(std::string_view value);

private:
    void* target_;
    origins_type origins_;
    alternative_service_type service_;
};

// One request's typed interim output lane. The protocol driver outlives this
// object; operations own their fields until completion.
class http_interim_response_output final {
public:
    using result_type = tl::expected<void, http_response_head_error>;
    using write_type = task<result_type> (*)(void*, const http_interim_response_head&);
    using sync_write_type = result_type (*)(void*, const http_interim_response_head&);
    http_interim_response_output(void* target, write_type write, const worker_ref& worker_value) noexcept :
        target_(target),
        write_(write),
        scope_(worker_value) {}
    http_interim_response_output(void* target, sync_write_type write_sync, const worker_ref& worker_value) noexcept :
        target_(target),
        write_sync_(write_sync),
        scope_(worker_value) {}

    // An interrupted inform() resets the request of `context_value`.
    [[nodiscard]] task<void> inform(const http_interim_response_head& response, operation_options operation, context& context_value);
    [[nodiscard]] task<result_type> try_inform(const http_interim_response_head& response, operation_options operation, context& context_value);
    // Answers a 100-continue expectation before the body is read, on the same
    // lane as inform() so the two heads never interleave. A final response
    // that has started already answered the expectation, and RFC 9110 §15.2
    // forbids any 1xx after it, so then nothing is written.
    [[nodiscard]] bool try_send_continue_sync() {
        if (write_sync_ == nullptr) {
            return false;
        }
        if (final_committed_) {
            return true;
        }
        auto lease = acquire_lane(output_active_, "interim response output is already active");
        require_accepted(write_sync_(target_, http_interim_response_head(http_status::continue_)));
        return true;
    }
    task<void> send_continue();
    void commit_final() {
        if (output_active_) {
            throw std::logic_error("interim response output is still active");
        }
        final_committed_ = true;
    }
    void reject_final() noexcept {
        final_committed_ = false;
    }

private:
    static void require_accepted(result_type result);
    template <typename result>
    [[nodiscard]] task<result> write_owned(http_status_code status, std::optional<http_field_snapshot> fields, operation_options operation, context& context_value);
    void* target_;
    write_type write_{nullptr};
    sync_write_type write_sync_{nullptr};
    bool final_committed_{};
    bool output_active_{};
    capability_scope scope_;
};

// The code request_stream::reset() chose; monostate selects the protocol's
// cancellation code (HTTP/2 CANCEL, H3_REQUEST_CANCELLED).
using request_reset_code = std::variant<std::monostate, http2_error_code, http3_error_code>;

// The dispatch coroutine owns both callbacks. On its worker, reset runs
// at most once; each priority() call reads the current value synchronously.
struct request_stream_control final {
    function_ref<void(request_reset_code) noexcept> reset_;
    function_ref<std::optional<http_priority>() noexcept> priority_;
    bool reset_requested_{false};

    void reset(request_reset_code error) noexcept {
        if (!reset_requested_) {
            reset_requested_ = true;
            reset_(error);
        }
    }
};

// Borrowed protocol channels outlive every context for this request.
struct context_request_channels final {
    http_interim_response_output* interim_output_{};
    http_connection_advertisement_output* connection_advertisements_{};
    http_push_output* push_output_{};
};

// Per-request protocol transport handles that live on the request's session
// coroutine frame and outlive every context dispatched for that request.
struct context_request_transport final {
    context_request_channels channels_{};
    request_stream_control* stream_control_{nullptr};
    request_body_state body_state_{};
    // A sequential transport can finish this response but forbid the next
    // request. Multiplexed transports do not bind a connection-wide verdict.
    bool* close_after_response_{};
};

// Per-request wire body reader and trailer handles that live on the request's
// body-dispatch coroutine frame and outlive every context reading that body.
struct context_request_body_binding final {
    using wire_read_all_fn_type = task<std::string_view> (*)(void* target, std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation);

    body_reader* wire_body_reader_{nullptr};
    void* wire_read_all_target_{nullptr};
    wire_read_all_fn_type wire_read_all_fn_{nullptr};
    const http_request_trailers* trailers_{nullptr};
    const bool* trailers_published_{nullptr};
};

// These borrows all end with a single request. Constructing the next
// request needs only its cancellation source, never the previous I/O lanes.
class context_request_io final {
public:
    using lazy_stop_token_fn_type = const ::ruvia::stop_token* (*)(void*, const ::ruvia::stop_token&) noexcept;

    explicit context_request_io(const ::ruvia::stop_token& stop) noexcept :
        stop_token_(stop) {}
    context_request_io(::ruvia::stop_token&&) = delete;

    void bind_request_transport(const context_request_transport& transport) noexcept {
        transport_ = &transport;
    }
    void bind_request_transport(context_request_transport&&) = delete;

    void bind_request_body_binding(const context_request_body_binding& binding) noexcept {
        body_binding_ = &binding;
    }
    void bind_request_body_binding(context_request_body_binding&&) = delete;

    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        if (lazy_stop_token_fn_ != nullptr) {
            return *lazy_stop_token_fn_(lazy_stop_target_, stop_token_.get());
        }
        return stop_token_.get();
    }

    // A transport that can observe the client leaving binds a request stop
    // that also fires then, on a request-local copy; `token` must observe the previous one and
    // outlive every context dispatched with these services.
    void bind_stop_token(const ::ruvia::stop_token& token, stop_source& request_stop) noexcept {
        stop_token_ = token;
        request_stop_ = &request_stop;
    }
    void bind_stop_token(::ruvia::stop_token&&, stop_source&) = delete;

    // A closed HTTP/1 socket does not itself cancel a blocking-pool wait
    // (in particular, while the request body still owns the read lane).
    void stop_request_waits() const noexcept {
        if (request_stop_ != nullptr) {
            request_stop_->request_stop();
        }
    }

    void bind_lazy_stop_token(void* target, lazy_stop_token_fn_type resolve) noexcept {
        lazy_stop_target_ = target;
        lazy_stop_token_fn_ = resolve;
    }

    [[nodiscard]] request_body_state body_state() const noexcept {
        return transport_ != nullptr ? transport_->body_state_ : request_body_state{};
    }

    void require_close_after_response() const noexcept {
        if (transport_ != nullptr && transport_->close_after_response_ != nullptr) {
            *transport_->close_after_response_ = true;
        }
    }

    [[nodiscard]] std::optional<http_priority> request_priority() const noexcept {
        const auto* control = stream_control();
        return control != nullptr ? control->priority_() : std::nullopt;
    }
    [[nodiscard]] bool request_reset() const noexcept {
        const auto* control = stream_control();
        return control != nullptr && control->reset_requested_;
    }

    [[nodiscard]] request_stream_control* stream_control() const noexcept {
        return transport_ != nullptr ? transport_->stream_control_ : nullptr;
    }

    [[nodiscard]] constexpr body_reader* wire_request_body() const noexcept {
        return body_binding_ != nullptr ? body_binding_->wire_body_reader_ : nullptr;
    }

    [[nodiscard]] constexpr bool has_wire_read_all() const noexcept {
        return body_binding_ != nullptr && body_binding_->wire_read_all_fn_ != nullptr;
    }

    [[nodiscard]] task<std::string_view> read_all_wire_request_body(std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation = {}) const {
        if (body_binding_ == nullptr || body_binding_->wire_read_all_fn_ == nullptr) {
            throw std::logic_error("wire request body does not support read_all");
        }
        return body_binding_->wire_read_all_fn_(body_binding_->wire_read_all_target_, body, reservation, max_bytes, std::move(operation));
    }

    [[nodiscard]] const http_request_trailers* request_trailers() const noexcept {
        if (body_binding_ == nullptr) {
            return nullptr;
        }
        if (body_binding_->trailers_published_ != nullptr && !*body_binding_->trailers_published_) {
            return nullptr;
        }
        return body_binding_->trailers_;
    }

    [[nodiscard]] http_interim_response_output* interim_output() const noexcept {
        return transport_ != nullptr ? transport_->channels_.interim_output_ : nullptr;
    }

    [[nodiscard]] http_connection_advertisement_output* connection_advertisements() const noexcept {
        return transport_ != nullptr ? transport_->channels_.connection_advertisements_ : nullptr;
    }

    [[nodiscard]] http_push_output* push_output() const noexcept {
        return transport_ != nullptr ? transport_->channels_.push_output_ : nullptr;
    }

private:
    const context_request_transport* transport_{};
    const context_request_body_binding* body_binding_{};
    std::reference_wrapper<const ::ruvia::stop_token> stop_token_;
    stop_source* request_stop_{};
    lazy_stop_token_fn_type lazy_stop_token_fn_{};
    void* lazy_stop_target_{};
};

}  // namespace detail

}  // namespace ruvia
