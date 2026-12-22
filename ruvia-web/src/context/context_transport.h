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

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class context;
class http_request_trailers;

namespace detail {

class http_field_snapshot;

struct streaming_access final {
    [[nodiscard]] static body_reader make_body_reader(const worker_ref& worker_value, void* target, body_reader::read_type::invoke_type read) noexcept {
        return body_reader(worker_value, target, read);
    }

    [[nodiscard]] static response_stream_writer make_response_stream_writer(const worker_ref& worker_value, void* target, operation_abort_source& interrupts, response_stream_writer::commit_type commit, response_stream_writer::write_type write, response_stream_writer::end_type end, response_stream_writer::sleep_type sleep, response_stream_writer::bind_context_type bind_context, response_stream_writer::release_context_type release_context, response_stream_writer::committed_type committed, response_stream_writer::aborted_type aborted) noexcept {
        return response_stream_writer(worker_value, target, interrupts, commit, write, end, sleep, bind_context, release_context, committed, aborted);
    }

    [[nodiscard]] static bool& output_lane(response_stream_writer& writer) noexcept {
        return writer.output_active_;
    }

    [[nodiscard]] static ::ruvia::capability_scope& capability_scope(response_stream_writer& writer) noexcept {
        return writer.operation_scope_;
    }

    // The preparation callback borrows its caller until this commit completes.
    // It runs inside the writer's output lane, before native head submission.
    [[nodiscard]] static task<stream_commit_result> commit_prepared(response_stream_writer& writer, function_ref<void()> prepare, operation_options operation);

    // The internal consumer pins immutable bytes until the awaited write finishes.
    // Public write() still takes an owning snapshot before returning its cold task.
    [[nodiscard]] static task<void> write_borrowed(response_stream_writer& writer, borrowed_text chunk, operation_options operation);

    static void abort_committed(response_stream_writer& writer) noexcept;

    static void bind_context(response_stream_writer& writer, context& context_value, stop_token stop_token_value) {
        writer.bind_context(context_value, std::move(stop_token_value));
    }

    static void release_context(response_stream_writer& writer) noexcept {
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
    using write_type = task<void> (*)(void*, const http_interim_response_head&);
    using sync_write_type = void (*)(void*, const http_interim_response_head&);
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
        write_sync_(target_, http_interim_response_head(http_status::continue_));
        return true;
    }
    task<void> send_continue();
    void commit_final() {
        if (output_active_) {
            throw std::logic_error("interim response output is still active");
        }
        final_committed_ = true;
    }

private:
    [[nodiscard]] task<void> write_owned(http_status_code status, http_field_snapshot fields, operation_options operation, context& context_value);
    void* target_;
    write_type write_{nullptr};
    sync_write_type write_sync_{nullptr};
    bool final_committed_{};
    bool output_active_{};
    operation_abort_source interrupts_;
    capability_scope scope_;
};

// The code request_stream::reset() chose; monostate selects the protocol's
// cancellation code (HTTP/2 CANCEL, H3_REQUEST_CANCELLED).
using request_reset_code = std::variant<std::monostate, http2_error_code, http3_error_code>;

// The dispatch coroutine owns both callbacks. On its worker, reset runs
// at most once; each priority() call reads the current value synchronously.
struct request_stream_control final {
    function_ref<void(request_reset_code)> reset_;
    function_ref<std::optional<http_priority>() noexcept> priority_;
    bool reset_requested_{false};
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
    void bind_stop_token(const ::ruvia::stop_token& token) noexcept {
        stop_token_ = token;
        lazy_stop_token_fn_ = nullptr;
        lazy_stop_target_ = nullptr;
    }
    void bind_stop_token(::ruvia::stop_token&&) = delete;

    void bind_lazy_stop_token(void* target, lazy_stop_token_fn_type resolve) noexcept {
        lazy_stop_target_ = target;
        lazy_stop_token_fn_ = resolve;
    }

    [[nodiscard]] request_body_state body_state() const noexcept {
        return transport_ != nullptr ? transport_->body_state_ : request_body_state{};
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
    lazy_stop_token_fn_type lazy_stop_token_fn_{};
    void* lazy_stop_target_{};
};

}  // namespace detail

}  // namespace ruvia
