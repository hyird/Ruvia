#include "ruvia/streaming.h"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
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

#include "context/context_access.h"
#include "context/http_field_snapshot.h"
#include "context/http_request_admission.h"
#include "context/response_stream_state.h"
#include "routing/route_stream_dispatch.h"
#include "routing/route_table.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/context.h"
#include "ruvia/detail/http_digest_fields.h"
#include "ruvia/function_ref.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/lane_lease.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_abort.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/value_or_task.h"
#include "ruvia/worker_ref.h"
#include "transport/tcp/transport_stream_end.h"

namespace {

constexpr const char* response_stream_lane_in_progress = "response stream output operation is already in progress";

}  // namespace

namespace ruvia {

detail::response_stream_handle::response_stream_handle(response_stream_channel& channel) :
    channel_(&channel),
    registration_(channel.operation_scope_, *this) {
    registration_.require_active();
}

detail::response_stream_handle::response_stream_handle(response_stream_handle&& other) noexcept :
    channel_(std::exchange(other.channel_, nullptr)),
    registration_(std::move(other.registration_), *this) {}

detail::response_stream_channel& detail::response_stream_handle::channel() const {
    if (channel_ == nullptr) {
        throw std::logic_error("response stream handle is no longer active");
    }
    return *channel_;
}

bool detail::response_stream_handle::aborted() const noexcept {
    return channel_ == nullptr || channel_->aborted();
}

response_stream_head::response_stream_head(detail::response_stream_channel& channel) :
    handle_(channel) {}
sse_head::sse_head(detail::response_stream_channel& channel) :
    head_(channel) {}
response_stream_writer::response_stream_writer(detail::response_stream_channel& channel) :
    handle_(channel) {}
sse_writer::sse_writer(detail::response_stream_channel& channel) :
    writer_(channel) {}

task<std::optional<std::string_view>> detail::read_text_chunk(task<std::optional<std::span<const std::byte>>> read) {
    const auto chunk = co_await std::move(read);
    if (!chunk) {
        co_return std::nullopt;
    }
    co_return as_chars(*chunk);
}

task<tl::expected<std::optional<std::string_view>, std::error_code>> detail::read_text_chunk(task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> read) {
    const auto chunk = co_await std::move(read);
    if (!chunk) {
        co_return tl::unexpected(chunk.error());
    }
    if (!*chunk) {
        co_return std::optional<std::string_view>{std::nullopt};
    }
    co_return std::optional<std::string_view>{as_chars(**chunk)};
}

namespace {

template <typename view_type>
task<std::optional<view_type>> read_body(function_ref<task<std::optional<std::span<const std::byte>>>(operation_options)> read, bool& read_active, operation_options operation) {
    auto lease = ruvia::acquire_lane(read_active, "request body read is already in progress");
    const auto chunk = co_await read(std::move(operation));
    if (!chunk) {
        co_return std::nullopt;
    }
    if constexpr (std::same_as<view_type, std::string_view>) {
        co_return as_chars(*chunk);
    } else {
        co_return *chunk;
    }
}

}  // namespace

task<std::optional<std::span<const std::byte>>> body_reader::read(operation_options operation) & {
    return operation_scope_.attach(read_body<std::span<const std::byte>>(read_, read_active_, std::move(operation)));
}

task<std::optional<std::string_view>> body_reader::read_text(operation_options operation) & {
    return operation_scope_.attach(read_body<std::string_view>(read_, read_active_, std::move(operation)));
}

bool detail::response_stream_channel::committed() const noexcept {
    return state_.committed();
}

bool detail::response_stream_channel::aborted() const noexcept {
    if (aborted_(target_)) {
        return true;
    }
    // A local reset can close the transport before the sink observes a
    // failed write. Never auto-finish an open response in that interval.
    if (context_ == nullptr || state_.ended()) {
        return false;
    }
    const auto& services = context_access::services(*context_);
    return services.connection_aborted() || services.io().request_reset();
}

void detail::response_stream_channel::require_unselected() const {
    // A saved head can outlive selection of a buffered response or a change
    // of output (upgrade or nested dispatch). Reject before touching the sink.
    const auto& services = context_access::services(*context_);
    if (services.response_output().response_stream() != this || committed() || context_access::has_response(*context_) || services.io().request_reset() || services.connection_aborted()) {
        throw std::logic_error("the request's response is already selected or unavailable");
    }
}

response_send_progress detail::response_stream_channel::send_progress() const noexcept {
    auto progress = state_.tracker().snapshot();
    if (progress.state_ == response_send_state::sending && aborted()) {
        progress.state_ = response_send_state::failed;
    }
    return progress;
}

template <typename start_type>
auto detail::response_stream_channel::run_interrupted_write_lane(operation_options operation, const char* operation_name, start_type start) -> decltype(start()) {
    auto lease = acquire_lane(output_active_, response_stream_lane_in_progress);
    auto reset = [request = context_]() noexcept {
        context_access::reset_interrupted_request(*request);
    };
    operation_abort_guard interrupt(worker_, operation, reset, operation_name);
    try {
        if constexpr (std::is_void_v<typename decltype(start())::value_type>) {
            co_await start();
            interrupt.throw_if_interrupted();
        } else {
            auto result = co_await start();
            interrupt.throw_if_interrupted();
            co_return result;
        }
    } catch (const std::bad_alloc&) {
        // A concurrent reset cannot turn allocation failure into a peer error.
        throw;
    } catch (...) {
        interrupt.throw_if_interrupted();
        throw;
    }
}

task<response_send_result> detail::response_stream_channel::send(value_or_task<http_response> source, operation_options operation, policy_state policy) {
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "send response", [this, policy, source = std::move(source)]() mutable -> task<response_send_result> {
        require_unselected();
        auto& tracker = state_.tracker();
        tracker.begin();
        try {
            std::optional opening{tracker.file_io(!source.ready())};
            auto response = co_await source;
            opening.reset();
            co_await context_access::prepare_stream_commit(*context_);
            if (policy == policy_state::pending) {
                context_access::apply_stream_policy(*context_, response);
            }
            const auto& services = context_access::services(*context_);
            const auto preparation = tail_.prepare(response, options_, worker_);
            const auto* ready = preparation.ready();
            const auto prepared = ready != nullptr ? *ready : co_await tail_.finish_prepare(preparation, response, options_, routes_, services);
            validate_response_stream_status(context_access::request(*context_), response.status());
            services.require_handler_time();
            if (aborted() || services.stop_token().stop_requested()) {
                throw inbound_transport_error(std::make_error_code(std::errc::operation_canceled), "response send interrupted");
            }
            if (auto* interim = context_access::interim_output(*context_)) {
                interim->commit_final();
            }
            const auto plan = prepared.write_plan_;
            tracker.sending(plan.send_body() ? plan.content_length() : 0);
            try {
                co_await send_(target_, response, plan);
            } catch (const std::invalid_argument&) {
                if (!committed()) {
                    if (auto* interim = context_access::interim_output(*context_)) {
                        interim->reject_final();
                    }
                }
                throw;
            }
            co_return response_send_result{plan.body_plan().response_status(), tracker.snapshot().body_bytes_};
        } catch (...) {
            tracker.finish(false);
            throw;
        }
    }));
}

template <typename writer_type>
task<std::optional<writer_type>> detail::response_stream_channel::commit(operation_options operation, function_ref<void()> prepare) {
    // run_interrupted_write_lane owns this closure until its task completes.
    // Forwarding prepares metadata under the same lease, before any sink I/O.
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream commit", [this, prepare]() -> task<std::optional<writer_type>> {
        require_unselected();
        if (prepare) {
            prepare();
        }
        co_await commit_(target_);
        if (state_.ended()) {
            co_return std::nullopt;
        }
        if constexpr (std::same_as<writer_type, sse_writer>) {
            context_access::services(*context_).enter_long_lived();
        }
        co_return writer_type(*this);
    }));
}

template task<std::optional<response_stream_writer>> detail::response_stream_channel::commit<response_stream_writer>(operation_options, function_ref<void()>);

task<std::optional<response_stream_writer>> response_stream_head::commit(operation_options operation) && {
    auto result = handle_.channel().commit<response_stream_writer>(std::move(operation));
    handle_.consume();
    return result;
}

task<std::optional<sse_writer>> sse_head::commit(operation_options operation) && {
    auto result = head_.handle_.channel().commit<sse_writer>(std::move(operation));
    head_.handle_.consume();
    return result;
}

task<void> detail::response_stream_channel::write(outbound_bytes&& chunk, operation_options operation) {
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream write", [this, chunk = std::move(chunk)] {
        return write_(target_, chunk.text(), chunk.shared());
    }));
}

task<void> detail::response_stream_channel::writev(std::vector<outbound_bytes>&& chunks, operation_options operation) {
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream writev", [this, chunks = std::move(chunks)] {
        return writev_(target_, chunks);
    }));
}

task<http_io_buffer> detail::response_stream_channel::write_reusable(http_io_buffer&& buffer, operation_options operation) {
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream write", [this, buffer = std::move(buffer)]() mutable -> task<http_io_buffer> {
        co_await write_(target_, buffer.view(), nullptr);
        buffer.clear();
        co_return std::move(buffer);
    }));
}

task<std::size_t> detail::response_stream_channel::write_file_some(int fd, std::uint64_t offset, std::size_t length, operation_options operation) {
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream file write", [this, fd, offset, length] {
        return file_write_(target_, fd, offset, length);
    }));
}

task<std::size_t> detail::response_stream_channel::wait_writable(operation_options operation) {
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream wait writable", [this] {
        return writable_(target_);
    }));
}

task<void> detail::streaming_access::write_borrowed(response_stream_channel& writer, borrowed_text chunk, operation_options operation) {
    return writer.operation_scope_.attach(writer.run_interrupted_write_lane(std::move(operation), "response stream write", [&writer, chunk] {
        return writer.write_(writer.target_, chunk.view(), nullptr);
    }));
}

void detail::streaming_access::abort_committed(response_stream_channel& writer) noexcept {
    if (writer.context_ != nullptr && writer.committed() && !writer.aborted()) {
        context_access::reset_interrupted_request(*writer.context_);
    }
}

task<void> response_stream_writer::write(outbound_bytes chunk, operation_options operation) & {
    return handle_.channel().write(std::move(chunk), std::move(operation));
}

task<void> response_stream_writer::writev(std::vector<outbound_bytes> chunks, operation_options operation) & {
    return handle_.channel().writev(std::move(chunks), std::move(operation));
}

task<http_io_buffer> response_stream_writer::write_reusable(http_io_buffer buffer, operation_options operation) & {
    return handle_.channel().write_reusable(std::move(buffer), std::move(operation));
}

#if defined(__linux__)
task<std::size_t> response_stream_writer::write_file_some(int fd, std::uint64_t offset, std::size_t length, operation_options operation) & {
    return handle_.channel().write_file_some(fd, offset, length, std::move(operation));
}
#endif

task<std::size_t> response_stream_writer::wait_writable(operation_options operation) & {
    return handle_.channel().wait_writable(std::move(operation));
}

task<void> response_stream_writer::writeln(outbound_bytes chunk, operation_options operation) & {
    auto& channel = handle_.channel();
    auto owned = std::move(chunk).take_text();
    owned.push_back('\n');
    return channel.write(std::move(owned), std::move(operation));
}

task<sleep_status> detail::response_stream_channel::sleep(timeout_duration duration, stop_token stop) {
    return operation_scope_.attach(start_linked_operation({.stop_token_ = std::move(stop)}, stop_token_, [target = target_, start_sleep = sleep_, duration](const operation_options& linked) {
        // The sink takes its own token before returning the cold task.
        return start_sleep(target, duration, linked.stop_token_);
    }));
}

task<sleep_status> response_stream_writer::sleep(timeout_duration duration, stop_token stop) & {
    return handle_.channel().sleep(duration, std::move(stop));
}

bool response_stream_writer::aborted() const noexcept {
    return handle_.aborted();
}

task<void> detail::response_stream_channel::finish(borrowed_response_headers trailers, operation_options operation, finish_from origin) {
    auto owned = http_field_snapshot::response_trailers(trailers.view());
    return operation_scope_.attach(run_interrupted_write_lane(std::move(operation), "response stream end", [this, origin, fields = std::move(owned)]() mutable {
        if (origin == finish_from::head) {
            require_unselected();
        }
        return end_(target_, std::move(fields));
    }));
}

task<void> response_stream_head::finish(borrowed_response_headers trailers, operation_options operation) && {
    auto result = handle_.channel().finish(trailers, std::move(operation), detail::response_stream_channel::finish_from::head);
    handle_.consume();
    return result;
}

task<void> sse_head::finish(borrowed_response_headers trailers, operation_options operation) && {
    return std::move(head_).finish(trailers, std::move(operation));
}

task<void> response_stream_writer::finish(borrowed_response_headers trailers, operation_options operation) && {
    auto result = handle_.channel().finish(trailers, std::move(operation));
    handle_.consume();
    return result;
}

task<sleep_status> sse_writer::sleep(timeout_duration duration, stop_token stop) & {
    return writer_.sleep(duration, std::move(stop));
}

bool sse_writer::aborted() const noexcept {
    return writer_.aborted();
}

task<void> sse_writer::finish(borrowed_response_headers trailers, operation_options operation) && {
    return std::move(writer_).finish(trailers, std::move(operation));
}

task<void> sse_writer::write(const sse_message& message, operation_options operation) & {
    auto& channel = writer_.handle_.channel();
    return channel.write(format_sse_message(message), std::move(operation));
}

task<void> sse_writer::write_comment(borrowed_text comment, operation_options operation) & {
    auto& channel = writer_.handle_.channel();
    return channel.write(format_sse_comment(comment.view()), std::move(operation));
}

task<std::optional<multipart_stream_part>> multipart_reader::read(operation_options operation) & {
    registration_.require_active();
    return operation_scope_.attach(read_task(std::move(operation)));
}

body_reader& multipart_reader::get_body_reader() const {
    registration_.require_active();
    return *body_reader_;
}

void multipart_reader::expire_capability() noexcept {
    operation_scope_.close();
    body_reader_ = nullptr;
    state_.emplace<expired_state_type>();
}

task<std::optional<multipart_stream_part>> multipart_reader::read_task(operation_options operation) {
    auto lease = ruvia::acquire_lane(read_active_, "multipart body read is already in progress");
    if (std::holds_alternative<failed_state_type>(state_)) {
        throw std::logic_error("multipart body consumption previously failed");
    }
    if (std::holds_alternative<expired_state_type>(state_)) {
        throw std::logic_error("multipart body lifetime has expired");
    }

    // A buffered part or a cached EOF needs no underlying body read. Check
    // admission before poll() can advance the parser on an expired call.
    const ruvia::operation_steps steps(std::move(operation));
    if (steps.interrupted_by(operation_abort_cause::cancelled)) {
        operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "multipart body read");
    }
    if (steps.interrupted_by(operation_abort_cause::timed_out)) {
        operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "multipart body read");
    }
    if (std::holds_alternative<finished_state_type>(state_)) {
        co_return std::nullopt;
    }
    const auto next_step = [&steps] {
        return ruvia::detail::next_step_or_timeout(steps, "multipart body read");
    };
    read_guard_type read_guard_value(*this);
    try {
        for (;;) {
            auto result_value = std::get<multipart_parser>(state_).poll();
            if (const auto* part = result_value.get_if<multipart_stream_part>()) {
                read_guard_value.commit();
                co_return *part;
            }
            if (result_value.holds<decode_complete>()) {
                while (co_await get_body_reader().read(next_step())) {
                }
                state_.emplace<finished_state_type>();
                read_guard_value.commit();
                co_return std::nullopt;
            }
            if (result_value.holds<decode_need_input>()) {
                auto chunk = co_await get_body_reader().read(next_step());
                if (!chunk) {
                    std::get<multipart_parser>(state_).finish_input();
                } else {
                    std::get<multipart_parser>(state_).feed(as_chars(*chunk));
                }
                continue;
            }
            if (const auto* failure = result_value.get_if<multipart_parse_failure>()) {
                throw make_http_protocol_error(failure->error());
            }
            throw std::logic_error("unexpected multipart poll result");
        }
    } catch (const std::system_error& error) {
        // An interrupted body read fed the parser nothing; parsing resumes on
        // the next read.
        if (steps.interrupted(error)) {
            read_guard_value.commit();
        }
        throw;
    }
}

namespace detail {

const http_response_stream_commit_plan* response_stream_state::commit_plan() const& noexcept {
    if (const auto* value = std::get_if<body_open_type>(&state_)) {
        return &value->plan_;
    }
    if (const auto* value = std::get_if<ended_type>(&state_)) {
        return &value->plan_;
    }
    if (const auto* value = std::get_if<aborted_after_commit_type>(&state_)) {
        return &value->plan_;
    }
    return nullptr;
}

void response_stream_state::bind_context(context* context_value) {
    if (!std::holds_alternative<unbound_type>(state_)) {
        throw std::logic_error("response stream context is already bound");
    }
    if (context_value == nullptr) {
        throw std::invalid_argument("response stream context binding is incomplete");
    }
    state_.emplace<bound_type>(context_value);
}

void response_stream_state::release_context() noexcept {
    if (std::holds_alternative<bound_type>(state_)) {
        state_.emplace<detached_type>();
    }
}

context& response_stream_state::bound_context() const {
    const auto* bound = std::get_if<bound_type>(&state_);
    if (bound == nullptr) {
        if (committed()) {
            throw std::logic_error("response stream is already committed");
        }
        throw std::logic_error("response stream context is not bound");
    }
    return *bound->context_;
}

void response_stream_state::mark_committed(http_response_stream_commit_plan plan) {
    if (committed() || aborted()) {
        throw std::logic_error("response stream is already committed");
    }
    switch (plan.head_disposition()) {
        case http_response_stream_head_disposition::body_open:
            state_.emplace<body_open_type>(plan);
            break;
        case http_response_stream_head_disposition::message_ended:
            state_.emplace<ended_type>(plan);
            break;
    }
}

void response_stream_state::record_etag() {
    if (etag_seen_) {
        throw std::invalid_argument("HTTP response ETag cannot occur in both headers and trailers");
    }
    etag_seen_ = true;
}

http_response_trailer_section http_streaming_response_compression::prepare_trailers(http_field_snapshot& trailers, response_stream_state& response_state) {
    auto fields = trailers.mutable_view();
    const auto section = validate_http_response_trailers(fields);
    if (section.has_etag()) {
        response_state.record_etag();
    }
    if (fields.empty() || compression_ == nullptr) {
        return section;
    }
    // Preserve the validation contract even for metadata we must discard.
    // A strong ETag, like a digest, cannot identify two different codings
    // (RFC 9110 §8.8.3.3). Already weak tags remain valid.
    const auto identity_metadata = [](const http_header_view& field) noexcept {
        return http_digest_field(field.name()) != http_digest_scope::none ||
            (http_ascii_equals_ignore_case(field.name(), "ETag") && !field.value().starts_with("W/"));
    };
    if (!response_state.committed()) {
        if (std::ranges::any_of(fields, identity_metadata)) {
            compression_ = nullptr;
        }
    } else if (active()) {
        const auto removed = std::ranges::remove_if(fields, identity_metadata);
        if (!removed.empty()) {
            return validate_http_response_trailers(fields.first(fields.size() - removed.size()));
        }
    }
    return section;
}

void response_stream_state::validate_batch(std::span<const outbound_bytes> chunks) {
    ensure_body_allowed();
    if (remaining_) {
        auto left = *remaining_;
        for (const auto& chunk : chunks) {
            if (chunk.size() > left) {
                mark_aborted();
                throw std::length_error("response batch exceeds Content-Length");
            }
            left -= chunk.size();
        }
    }
}

void response_stream_state::mark_ended() {
    tracker_.finish(true);
    if (ended()) {
        return;
    }
    if (auto* value = std::get_if<body_open_type>(&state_)) {
        auto plan = value->plan_;
        state_.emplace<ended_type>(plan);
        return;
    }
    throw std::logic_error("response stream is not committed");
}

void response_stream_state::mark_aborted() noexcept {
    tracker_.finish(false);
    if (aborted()) {
        return;
    }
    if (const auto* committed_plan = commit_plan()) {
        const auto plan = *committed_plan;
        state_.emplace<aborted_after_commit_type>(plan);
        return;
    }
    state_.emplace<aborted_before_commit_type>();
}

void response_stream_state::ensure_body_allowed() const {
    if (aborted()) {
        throw std::logic_error("response stream is aborted");
    }
    if (ended()) {
        throw std::logic_error("response stream is already ended");
    }
    if (!std::holds_alternative<body_open_type>(state_)) {
        throw std::logic_error("response does not allow a stream body");
    }
}

response_stream_state::finish_step response_stream_state::plan_finish(bool has_trailers) const {
    if (aborted()) {
        throw std::logic_error("response stream is aborted");
    }
    if (ended()) {
        if (has_trailers) {
            throw std::logic_error("response stream is already ended");
        }
        return finish_step::complete;
    }
    const auto* plan = commit_plan();
    if (plan == nullptr) {
        return finish_step::commit_head;
    }
    if (has_trailers && !plan->status_permits_trailers()) {
        throw std::logic_error("response status does not permit trailers");
    }
    return finish_step::finish_body;
}

}  // namespace detail

}  // namespace ruvia
