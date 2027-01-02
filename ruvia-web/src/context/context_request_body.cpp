#include "context/context_request_body.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "context/context_access.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/byte_view.h"
#include "ruvia/context.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_error.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_status.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "server/connection/inbound_buffer_ops.h"
#include "transport/inbound_buffer.h"

namespace ruvia {

namespace {

[[nodiscard]] multipart_boundary get_multipart_boundary(const http_request& request) {
    const auto boundary = parse_multipart_boundary(request.header("Content-Type").value_or(std::string_view{}));
    if (boundary) {
        return *boundary;
    }
    throw make_http_protocol_error(boundary.error());
}

inline constexpr std::size_t inline_request_decode_bytes = 64 * 1024;

// The field parser already omits identity tokens.
[[nodiscard]] http_content_coding_field_result parse_non_identity_codings(const http_request& request, detail::unsupported_request_content_coding::read_type read) {
    const auto parsed_coding = parse_http_request_content_coding(request);
    if (const auto* invalid = parsed_coding.invalid()) {
        throw http_protocol_error(invalid->status(), static_text{"invalid_content_encoding"}, "invalid request Content-Encoding");
    }
    if (parsed_coding.unsupported() != nullptr) {
        throw detail::unsupported_request_content_coding(read);
    }
    return parsed_coding;
}

void require_streaming_identity_request_coding(const http_request& request) {
    const auto parsed = parse_non_identity_codings(request, detail::unsupported_request_content_coding::read_type::streaming);
    if (!parsed.codings().empty()) {
        throw detail::unsupported_request_content_coding(detail::unsupported_request_content_coding::read_type::streaming);
    }
}

void require_request_body_read(const operation_steps& steps) {
    if (steps.interrupted_by(ruvia::operation_abort_cause::cancelled)) {
        ruvia::operation_abort_guard::throw_cause(ruvia::operation_abort_cause::cancelled, "request body read");
    }
    if (steps.interrupted_by(ruvia::operation_abort_cause::timed_out)) {
        ruvia::operation_abort_guard::throw_cause(ruvia::operation_abort_cause::timed_out, "request body read");
    }
}

void* allocate_codec_memory(std::size_t bytes, std::size_t alignment, void* raw_context) {
    auto& reservation = *static_cast<inbound_buffer_reservation*>(raw_context);
    const auto previous = reservation.bytes();
    if (bytes > (std::numeric_limits<std::size_t>::max)() - previous) {
        throw inbound_buffer_limit_error();
    }
    reservation.resize_to(previous + bytes);
    try {
        if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            return ::operator new(bytes, std::align_val_t(alignment));
        }
        return ::operator new(bytes);
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

void deallocate_codec_memory(void* pointer, std::size_t bytes, std::size_t alignment, void* raw_context) noexcept {
    if (pointer == nullptr) {
        return;
    }
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
        ::operator delete(pointer, std::align_val_t(alignment));
    } else {
        ::operator delete(pointer);
    }
    auto& reservation = *static_cast<inbound_buffer_reservation*>(raw_context);
    reservation.shrink_to(reservation.bytes() - bytes);
}

// Native callbacks retain the reservation's address until the last decoder is gone.
class request_codec_memory final {
public:
    explicit request_codec_memory(inbound_buffer_account* account) :
        reservation_(account) {
        if (account != nullptr) {
            const http_codec_allocation_callbacks callbacks{
                .context_ = &reservation_,
                .allocate_ = &allocate_codec_memory,
                .deallocate_ = &deallocate_codec_memory,
            };
            memory_.emplace((std::numeric_limits<std::size_t>::max)(), callbacks);
        }
    }

    [[nodiscard]] http_codec_memory* get() & noexcept RUVIA_LIFETIMEBOUND {
        return memory_ ? &*memory_ : nullptr;
    }

private:
    inbound_buffer_reservation reservation_;
    std::optional<http_codec_memory> memory_;
};

[[nodiscard]] std::size_t saturating_size_mul(std::size_t left, std::size_t right) noexcept {
    if (left == 0 || right == 0) {
        return 0;
    }
    constexpr auto max_value = (std::numeric_limits<std::size_t>::max)();
    return left > max_value / right ? max_value : left * right;
}

[[nodiscard]] std::size_t estimate_offload_decode_budget(std::span<const http_content_coding> codings, std::size_t max_decoded_bytes) noexcept {
    std::size_t codec_peak = 0;
    for (const auto coding : codings) {
        std::size_t stage_codec = 256 * 1024;
        if (coding == http_content_coding::zstd) {
            stage_codec = 9 * 1024 * 1024;
        } else if (coding == http_content_coding::brotli) {
            stage_codec = 1024 * 1024;
        }
        // A layer can still own its dictionary while the next consumes its window.
        codec_peak = saturating_add(codec_peak, stage_codec);
    }
    return saturating_add(codec_peak, saturating_add(saturating_size_mul(max_decoded_bytes, 3), inline_request_decode_bytes));
}

// parse_non_identity_codings already produced a nonempty stack of supported codecs.
[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_accounted_http_content(std::span<const http_content_coding> codings, std::string_view input, std::size_t max_decoded_bytes, inbound_buffer_account* account) {
    if (input.empty()) {
        return std::string{};
    }
    request_codec_memory memory(account);
    inbound_buffer_reservation edges(account);
    edges.resize_to((codings.size() - 1) * http_content_decode_edge_bytes);
    struct accounted_output final {
        inbound_buffer_reservation reservation_;
        std::string text_;
    } output{inbound_buffer_reservation(account), {}};
    const http_decoded_content_sink sink{&output, [](void* raw, std::string_view chunk) {
        auto& target = *static_cast<accounted_output*>(raw);
        detail::inbound_append(target.text_, target.reservation_, chunk);
    }};
    const http_content_decode_options options{.max_decoded_bytes_ = max_decoded_bytes, .memory_ = memory.get()};
    if (const auto error = decode_content_layers(codings, input, options, sink)) {
        return tl::unexpected(*error);
    }
    return std::move(output.text_);
}

}  // namespace

namespace detail {

namespace {

struct partial_wire_read_guard final {
    const std::string& buffer_;
    std::size_t before_;
    std::size_t& consumed_;
    bool committed_{false};

    ~partial_wire_read_guard() {
        if (!committed_ && buffer_.size() > before_) {
            consumed_ += buffer_.size() - before_;
        }
    }
};

void charge_wire_bytes(std::size_t wire_limit, std::size_t& consumed, std::size_t bytes) {
    if (wire_limit != 0 && (consumed > wire_limit || bytes > wire_limit - consumed)) {
        throw make_http_protocol_error(http_request_body_failure::too_large);
    }
    consumed += bytes;
}

}  // namespace

class decoded_request_body_pipeline final {
public:
    decoded_request_body_pipeline(const context_services& services, std::span<const http_content_coding> codings) :
        codec_memory_(services.inbound_buffers()),
        windows_(services.inbound_buffers()),
        decoder_(codings, {.max_decoded_bytes_ = services.max_decoded_request_body_bytes(), .memory_ = codec_memory_.get()}, windows_),
        window_limit_(std::clamp(services.max_decoded_request_body_bytes(), std::size_t{1}, http_content_coding_stack_decoder::chunk_bytes)) {
        if (auto* account = services.inbound_buffers()) {
            window_limit_ = (std::min)(window_limit_, (std::max)(std::size_t{256}, account->available()));
        }
    }

    // Scratch never crosses a suspension. A small first chunk need not pin
    // a full output window until the next body read.
    [[nodiscard]] http_content_decode_result decode() {
        std::array<char, http_content_coding_stack_decoder::chunk_bytes> scratch;
        const auto target = output_.prepare(std::span(scratch).first(window_limit_));
        const auto step = decoder_.decode(pending_, target, window_limit_);
        if (const auto* chunk = step.get_if<decode_output>()) {
            return {step.consumed_bytes(), decode_output(output_.retain(chunk->text(), window_limit_, decoder_))};
        }
        return step;
    }

    request_codec_memory codec_memory_;
    inbound_buffer_reservation windows_;
    http_content_coding_stack_decoder decoder_;
    std::size_t window_limit_;
    http_content_coding_stack_decoder::window output_;
    // Borrows the request or raw_encoded_ between reads, never a live I/O buffer.
    std::string_view pending_;
};

decoded_request_body_stream::decoded_request_body_stream(const http_request& request, const context_services& services) noexcept :
    request_(request),
    services_(services),
    facade_(make_body_reader_facade(services.worker(), *this)),
    decoded_body_reservation_(services.inbound_buffers()),
    raw_encoded_reservation_(services.inbound_buffers()) {}

decoded_request_body_stream::~decoded_request_body_stream() {
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
}

void decoded_request_body_stream::release_delivered_prefix() noexcept {
    if (phase_ == stream_phase::prefix_delivered) {
        inbound_clear_retaining_small(decoded_body_, decoded_body_reservation_);
        phase_ = stream_phase::streaming;
    }
}

void decoded_request_body_stream::ensure_initialized() {
    if (!content_coding_) {
        content_coding_.emplace(parse_non_identity_codings(request_, unsupported_request_content_coding::read_type::decoded));
    }
}

void decoded_request_body_stream::commit_decoded_body(std::string decoded_value) {
    // Retire raw_encoded_ before charging decoded_body_ to avoid
    // transient double counting against the worker's inbound buffer budget.
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
    content_coding_.reset();
    raw_encoded_eof_ = false;
    offload_needed_ = false;
    borrowed_body_.reset();
    const auto needed_bytes = inbound_string_heap_bytes(decoded_value);
    decoded_body_reservation_.resize_to(needed_bytes);
    decoded_body_ = std::move(decoded_value);
    decoded_body_reservation_.shrink_to(inbound_string_heap_bytes(decoded_body_));
    total_decoded_bytes_ = decoded_body_.size();
    eof_reached_ = true;
    phase_ = stream_phase::buffered;
}

void decoded_request_body_stream::clear_staged_buffers() noexcept {
    pipeline_.reset();
    content_coding_.reset();
    raw_encoded_eof_ = false;
    offload_needed_ = false;
    borrowed_body_.reset();
    inbound_discard(raw_encoded_, raw_encoded_reservation_);
    inbound_discard(decoded_body_, decoded_body_reservation_);
}

void decoded_request_body_stream::note_failure(const operation_steps& steps) noexcept {
    phase_ = stream_phase::failed;
    try {
        throw;
    } catch (const std::system_error& error) {
        if (steps.interrupted(error)) {
            phase_ = (total_decoded_bytes_ == 0 && pipeline_ == nullptr) ? stream_phase::fresh : stream_phase::streaming;
            return;
        }
    } catch (...) {
    }
    clear_staged_buffers();
}

task<std::optional<std::span<const std::byte>>> decoded_request_body_stream::read(operation_options operation) {
    auto lane = acquire_lane(operation_active_, "request body read is already in progress");
    if (phase_ == stream_phase::discarded) {
        throw std::logic_error("request body was discarded");
    }
    if (phase_ == stream_phase::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
    const operation_steps steps(std::move(operation));
    require_request_body_read(steps);
    if (eof_reached_) {
        co_return std::nullopt;
    }
    release_delivered_prefix();
    if (!decoded_body_.empty()) {
        // An interrupted read-all consumed this prefix from the wire but never
        // delivered it. The direct identity path did not charge decoded bytes;
        // the incremental path already did. Keep the view until the next read.
        if (phase_ == stream_phase::fresh) {
            total_decoded_bytes_ = decoded_body_.size();
        }
        phase_ = stream_phase::prefix_delivered;
        co_return as_bytes(decoded_body_);
    }
    try {
        ensure_initialized();
        co_return co_await read_chunk_unlocked(steps);
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

task<std::optional<std::span<const std::byte>>> decoded_request_body_stream::read_chunk_unlocked(const operation_steps& steps) {
    auto* const wire = services_.io().wire_request_body();
    const auto codings = content_coding_->codings();
    for (;;) {
        if (!pipeline_ || (!pipeline_->decoder_.has_pending_work() && pipeline_->pending_.empty())) {
            std::optional<byte_view> chunk;
            bool fresh_wire = false;
            if (!raw_encoded_.empty()) {
                // An interrupted buffered read may already own a prefix or the entire wire body.
                chunk = as_bytes(raw_encoded_);
            } else if (wire != nullptr && !raw_encoded_eof_) {
                chunk = co_await wire->read(next_step_or_timeout(steps, "request body read"));
                fresh_wire = true;
            } else if (wire == nullptr && phase_ == stream_phase::fresh && !request_.body_bytes().empty()) {
                chunk = request_.body_bytes();
                fresh_wire = true;
            }
            phase_ = stream_phase::streaming;
            if (!chunk) {
                if (pipeline_) {
                    if (const auto failure = pipeline_->decoder_.finish_input()) {
                        throw make_http_protocol_error(*failure, http_coding_field::content_encoding);
                    }
                    pipeline_.reset();
                }
                inbound_discard(raw_encoded_, raw_encoded_reservation_);
                eof_reached_ = true;
                co_return std::nullopt;
            }
            if (fresh_wire) {
                charge_wire_bytes(services_.route_body_limit(), wire_bytes_consumed_, chunk->size());
            }
            if (codings.empty()) {
                const auto max_size = (std::numeric_limits<std::size_t>::max)();
                total_decoded_bytes_ = chunk->size() > max_size - total_decoded_bytes_ ? max_size : total_decoded_bytes_ + chunk->size();
                co_return chunk;
            }
            if (!pipeline_) {
                pipeline_ = std::make_unique<decoded_request_body_pipeline>(services_, codings);
            }
            pipeline_->pending_ = as_chars(*chunk);
        }

        auto& pending = pipeline_->pending_;
        const auto step = pipeline_->decode();
        pending.remove_prefix(step.consumed_bytes());
        if (pending.empty()) {
            pending = {};
            if (!raw_encoded_.empty()) {
                inbound_clear_retaining_small(raw_encoded_, raw_encoded_reservation_);
            }
        }
        if (const auto* output = step.get_if<decode_output>()) {
            // A decoder started by the outer callback may have a wider limit
            // than the route that is now consuming the rest of its output.
            const auto limit = services_.max_decoded_request_body_bytes();
            if (total_decoded_bytes_ > limit || output->text().size() > limit - total_decoded_bytes_) {
                throw make_http_protocol_error(http_request_body_failure::too_large);
            }
            // Only unconsumed transport bytes need owning across suspension.
            if (wire != nullptr && !pending.empty() && raw_encoded_.empty()) {
                inbound_append(raw_encoded_, raw_encoded_reservation_, pending);
                pending = raw_encoded_;
            }
            total_decoded_bytes_ += output->text().size();
            co_return output->bytes();
        }
        if (const auto* failure = step.get_if<http_content_decode_failure>()) {
            throw make_http_protocol_error(failure->error(), http_coding_field::content_encoding);
        }
    }
}

task<std::string_view> decoded_request_body_stream::read_all_uncompressed_fresh(const operation_steps& steps, std::size_t effective_limit) {
    if (services_.io().wire_request_body() == nullptr && decoded_body_.empty()) {
        const auto raw = request_.body_bytes();
        if (raw.size() > effective_limit) {
            throw make_http_protocol_error(http_request_body_failure::too_large);
        }
        borrowed_body_ = as_chars(raw);
        total_decoded_bytes_ = raw.size();
        eof_reached_ = true;
        phase_ = stream_phase::buffered;
        co_return *borrowed_body_;
    }
    const auto already_outside = wire_bytes_consumed_ > decoded_body_.size() ? wire_bytes_consumed_ - decoded_body_.size() : 0;
    if (already_outside > effective_limit) {
        throw make_http_protocol_error(http_request_body_failure::too_large);
    }
    const auto read_limit = effective_limit - already_outside;
    const auto before = decoded_body_.size();
    partial_wire_read_guard guard{decoded_body_, before, wire_bytes_consumed_};
    const auto body_view = co_await services_.io().read_all_wire_request_body(
        decoded_body_,
        decoded_body_reservation_,
        read_limit,
        next_step_or_timeout(steps, "request body read"));
    guard.committed_ = true;
    wire_bytes_consumed_ += decoded_body_.size() > before ? decoded_body_.size() - before : body_view.size();
    if (body_view.size() > effective_limit) {
        throw make_http_protocol_error(http_request_body_failure::too_large);
    }
    if (decoded_body_.empty() && !body_view.empty()) {
        borrowed_body_ = body_view;
    } else {
        borrowed_body_.reset();
    }
    total_decoded_bytes_ = body_view.size();
    eof_reached_ = true;
    phase_ = stream_phase::buffered;
    co_return borrowed_body_ ? *borrowed_body_ : std::string_view(decoded_body_);
}

task<std::string_view> decoded_request_body_stream::read_all_encoded_raw(const operation_steps& steps, std::size_t wire_limit) {
    if (raw_encoded_eof_) {
        co_return raw_encoded_.empty() && services_.io().wire_request_body() == nullptr
            ? as_chars(request_.body_bytes())
            : std::string_view(raw_encoded_);
    }
    if (services_.io().wire_request_body() == nullptr) {
        const auto view = as_chars(request_.body_bytes());
        charge_wire_bytes(wire_limit, wire_bytes_consumed_, view.size());
        raw_encoded_eof_ = true;
        co_return view;
    }
    if (services_.io().has_wire_read_all()) {
        const auto already_outside = wire_bytes_consumed_ > raw_encoded_.size() ? wire_bytes_consumed_ - raw_encoded_.size() : 0;
        if (wire_limit != 0 && already_outside > wire_limit) {
            throw make_http_protocol_error(http_request_body_failure::too_large);
        }
        const auto max_wire_bytes = wire_limit != 0 ? wire_limit - already_outside : (std::numeric_limits<std::size_t>::max)();
        const auto before = raw_encoded_.size();
        partial_wire_read_guard guard{raw_encoded_, before, wire_bytes_consumed_};
        const auto view = co_await services_.io().read_all_wire_request_body(
            raw_encoded_,
            raw_encoded_reservation_,
            max_wire_bytes,
            next_step_or_timeout(steps, "request body read"));
        guard.committed_ = true;
        wire_bytes_consumed_ += raw_encoded_.size() > before ? raw_encoded_.size() - before : view.size();
        raw_encoded_eof_ = true;
        co_return view;
    }
    for (;;) {
        const auto chunk = co_await services_.io().wire_request_body()->read(next_step_or_timeout(steps, "request body read"));
        if (!chunk) {
            raw_encoded_eof_ = true;
            break;
        }
        charge_wire_bytes(wire_limit, wire_bytes_consumed_, chunk->size());
        inbound_append(raw_encoded_, raw_encoded_reservation_, as_chars(*chunk));
    }
    co_return std::string_view(raw_encoded_);
}

task<std::string_view> decoded_request_body_stream::decode_all_offloaded(const operation_steps& steps, std::size_t effective_limit, std::string_view raw_encoded_view) {
    const auto& codings = *content_coding_;
    const auto coding_span = codings.codings();
    auto* const account = services_.inbound_buffers();
    if (!offload_needed_ && raw_encoded_view.size() <= inline_request_decode_bytes) {
        auto inline_decoded = decode_accounted_http_content(coding_span, raw_encoded_view, inline_request_decode_bytes, account);
        if (inline_decoded.has_value()) {
            commit_decoded_body(std::move(*inline_decoded));
            co_return std::string_view(decoded_body_);
        }
        if (inline_decoded.error() != http_content_decode_error::decoded_size_exceeded) {
            throw make_http_protocol_error(inline_decoded.error(), http_coding_field::content_encoding);
        }
        offload_needed_ = true;
    }
    // Retain or charge the encoded payload in owned storage so no uncharged
    // duplicate buffer crosses the blocking-pool boundary.
    if (raw_encoded_.empty() && !raw_encoded_view.empty()) {
        inbound_append(raw_encoded_, raw_encoded_reservation_, raw_encoded_view);
    }
    const auto step_options = next_step_or_timeout(steps, "request body read");
    const operation_deadline offload_deadline(step_options.timeout_);
    const linked_operation_options offload_options(step_options, services_.stop_token());
    if (offload_options.options().stop_token_.stop_requested()) {
        operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "request body read");
    }
    if (offload_deadline.expired()) {
        operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "request body read");
    }
    std::string offload_encoded;
    inbound_buffer_reservation offload_copy_reservation(account);
    const bool moved_raw_encoded = !step_options.timeout_.has_value() && !step_options.stop_token_.has_state();
    if (moved_raw_encoded) {
        offload_encoded = std::move(raw_encoded_);
    } else if (!raw_encoded_.empty()) {
        inbound_append(offload_encoded, offload_copy_reservation, raw_encoded_);
    }
    std::size_t offload_budget_bytes = 0;
    inbound_buffer_reservation offload_work_reservation(account);
    if (account != nullptr) {
        offload_budget_bytes = (std::min)(estimate_offload_decode_budget(coding_span, effective_limit), account->available());
        if (offload_budget_bytes == 0) {
            if (moved_raw_encoded) {
                raw_encoded_ = std::move(offload_encoded);
            }
            throw inbound_buffer_limit_error();
        }
        offload_work_reservation.resize_to(offload_budget_bytes);
    }
    struct offload_decode_outcome final {
        std::string encoded_;
        tl::expected<std::string, http_content_decode_error> decoded_;
    };
    auto result = co_await run_blocking_joined(
        services_.worker(),
        [codings, encoded = std::move(offload_encoded), effective_limit, offload_budget_bytes]() mutable {
        const auto span = codings.codings();
        if (offload_budget_bytes == 0) {
            auto decoded = decode_accounted_http_content(span, encoded, effective_limit, nullptr);
            return offload_decode_outcome{std::move(encoded), std::move(decoded)};
        }
        inbound_buffer_budget local_budget(offload_budget_bytes);
        inbound_buffer_account local_account(local_budget, offload_budget_bytes);
        auto decoded = decode_accounted_http_content(span, encoded, effective_limit, &local_account);
        return offload_decode_outcome{std::move(encoded), std::move(decoded)};
    },
        offload_options.options());
    offload_work_reservation.clear();
    offload_copy_reservation.clear();
    if (moved_raw_encoded && !result.completed()) {
        inbound_discard(raw_encoded_, raw_encoded_reservation_);
    }
    if (result.status() == blocking_status::timed_out) {
        operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "request body read");
    }
    if (result.status() == blocking_status::cancelled) {
        operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "request body read");
    }
    auto outcome = std::move(result).take_value();
    if (moved_raw_encoded) {
        // Restore retry input before observing cancellation or timeout.
        raw_encoded_ = std::move(outcome.encoded_);
    }
    if (offload_options.options().stop_token_.stop_requested()) {
        operation_abort_guard::throw_cause(operation_abort_cause::cancelled, "request body read");
    }
    if (offload_deadline.expired()) {
        operation_abort_guard::throw_cause(operation_abort_cause::timed_out, "request body read");
    }
    if (!outcome.decoded_.has_value()) {
        throw make_http_protocol_error(outcome.decoded_.error(), http_coding_field::content_encoding);
    }
    commit_decoded_body(std::move(*outcome.decoded_));
    co_return std::string_view(decoded_body_);
}

task<std::string_view> decoded_request_body_stream::read_all_buffered(operation_options operation) {
    auto lane = acquire_lane(operation_active_, "buffered request body operation is already active");
    if (phase_ == stream_phase::discarded) {
        throw std::logic_error("request body was discarded");
    }
    if (phase_ == stream_phase::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
    const operation_steps steps(std::move(operation));
    require_request_body_read(steps);
    if (phase_ == stream_phase::buffered) {
        co_return borrowed_body_ ? *borrowed_body_ : std::string_view(decoded_body_);
    }
    release_delivered_prefix();
    try {
        const auto effective_limit = services_.max_decoded_request_body_bytes();
        const auto wire_limit = services_.route_body_limit();
        ensure_initialized();
        if (content_coding_->codings().empty()) {
            if (phase_ == stream_phase::fresh && ((services_.io().wire_request_body() == nullptr && decoded_body_.empty()) || services_.io().has_wire_read_all())) {
                co_return co_await read_all_uncompressed_fresh(steps, effective_limit);
            }
        } else if (phase_ == stream_phase::fresh && services_.worker().blocking_pool() != nullptr && effective_limit > inline_request_decode_bytes) {
            const auto raw_encoded_view = co_await read_all_encoded_raw(steps, wire_limit);
            co_return co_await decode_all_offloaded(steps, effective_limit, raw_encoded_view);
        }
        // Account for bytes already returned via streaming read() so a buffered
        // follow-up cannot exceed the decoded body limit cumulatively.
        if (total_decoded_bytes_ > effective_limit) {
            throw make_http_protocol_error(http_request_body_failure::too_large);
        }
        while (!eof_reached_) {
            require_request_body_read(steps);
            const auto chunk = co_await read_chunk_unlocked(steps);
            if (!chunk) {
                break;
            }
            if (total_decoded_bytes_ > effective_limit || chunk->size() > effective_limit - decoded_body_.size()) {
                throw make_http_protocol_error(http_request_body_failure::too_large);
            }
            inbound_append(decoded_body_, decoded_body_reservation_, as_chars(*chunk));
        }
        phase_ = stream_phase::buffered;
        co_return std::string_view(decoded_body_);
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

task<void> decoded_request_body_stream::discard(operation_options operation) {
    auto lane = acquire_lane(operation_active_, "buffered request body operation is already active");
    if (phase_ == stream_phase::failed) {
        throw std::logic_error("request body consumption previously failed");
    }
    const operation_steps steps(std::move(operation));
    require_request_body_read(steps);
    if (phase_ == stream_phase::buffered || phase_ == stream_phase::discarded) {
        co_return;
    }
    release_delivered_prefix();
    try {
        if (auto* wire = services_.io().wire_request_body()) {
            const auto wire_limit = services_.route_body_limit();
            while (const auto chunk = co_await wire->read(next_step_or_timeout(steps, "request body read"))) {
                charge_wire_bytes(wire_limit, wire_bytes_consumed_, chunk->size());
            }
        }
        clear_staged_buffers();
        eof_reached_ = true;
        phase_ = stream_phase::discarded;
    } catch (...) {
        note_failure(steps);
        throw;
    }
}

}  // namespace detail

namespace {

template <typename result_type>
task<result_type> read_request_body(const context& context_value, operation_options operation) {
    const auto view = co_await detail::context_access::request_body_stream(context_value).read_all_buffered(std::move(operation));
    if constexpr (std::is_same_v<result_type, std::span<const std::byte>>) {
        co_return as_bytes(view);
    } else {
        co_return result_type(view);
    }
}

task<std::vector<multipart_part>> read_request_multipart(const context& context_value, operation_options operation) {
    const auto boundary = get_multipart_boundary(detail::context_access::request(context_value));
    const auto request_body = co_await detail::context_access::request_body_stream(context_value).read_all_buffered(std::move(operation));
    auto parsed = parse_multipart_body(request_body, {.boundary_ = boundary});
    if (!parsed) {
        throw make_http_protocol_error(parsed.error());
    }
    co_return std::move(*parsed);
}

}  // namespace

namespace detail {

multipart_reader make_request_multipart_reader(const http_request& request, body_reader& body_stream) {
    require_streaming_identity_request_coding(request);
    const auto boundary = get_multipart_boundary(request);
    return multipart_reader(body_stream, {.boundary_ = boundary});
}

task<tl::expected<std::string_view, request_bind_error>> try_read_unscoped_request_body_text(context& context_value, operation_options operation) {
    try {
        co_return co_await read_unscoped_request_body_text(context_value, std::move(operation));
    } catch (const unsupported_request_content_coding& error) {
        co_return tl::unexpected(request_bind_error(http_status::unsupported_media_type, request_bind_error_code::unsupported_content_coding, "unsupported_content_coding", error.what(), {}, {}, std::string(error.accepted_codings())));
    } catch (const http_protocol_error& error) {
        const auto error_code = error.status() == http_status::content_too_large ? request_bind_error_code::payload_too_large : request_bind_error_code::invalid_format;
        co_return tl::unexpected(request_bind_error(error.status(), error_code, std::string(error.code()), std::string(error.what())));
    } catch (const inbound_buffer_limit_error& error) {
        co_return tl::unexpected(request_bind_error(http_status::service_unavailable, request_bind_error_code::buffer_limit_exceeded, "buffer_limit_exceeded", error.what()));
    } catch (const http_content_codec_error& error) {
        co_return tl::unexpected(request_bind_error(http_status::bad_request, request_bind_error_code::read_failed, "content_decoding_failed", error.what()));
    }
}

task<std::string_view> read_unscoped_request_body_text(context& context_value, operation_options operation) {
    return context_access::request_body_stream(context_value).read_all_buffered(std::move(operation));
}

}  // namespace detail

void context_body::require_non_tunnel() const {
    if (tunnel_request_) {
        throw std::logic_error("a tunnel request carries no content: its bytes belong to accept_tunnel()");
    }
}

request_body_state context_body::state() const noexcept {
    return detail::context_access::services(*owner_).io().body_state();
}

task<std::string_view> context_body::read_text(operation_options operation) const {
    require_non_tunnel();
    return owner_->operation_scope().attach(detail::read_unscoped_request_body_text(*owner_, std::move(operation)));
}

task<std::span<const std::byte>> context_body::read_bytes(operation_options operation) const {
    require_non_tunnel();
    return owner_->operation_scope().attach(read_request_body<std::span<const std::byte>>(*owner_, std::move(operation)));
}

task<std::string> context_body::read_string(operation_options operation) const {
    require_non_tunnel();
    return owner_->operation_scope().attach(read_request_body<std::string>(*owner_, std::move(operation)));
}

task<std::vector<multipart_part>> context_body::multipart(operation_options operation) const {
    require_non_tunnel();
    return owner_->operation_scope().attach(read_request_multipart(*owner_, std::move(operation)));
}

multipart_reader context_body::multipart_stream() const {
    require_non_tunnel();
    return detail::make_request_multipart_reader(detail::context_access::request(*owner_), stream());
}

task<void> context_body::discard(operation_options operation) const {
    require_non_tunnel();
    return owner_->operation_scope().attach(owner_->request_storage_.body_stream_.discard(std::move(operation)));
}

namespace {

task<bool> discard_body_or_close_task(context& request, operation_options operation) {
    try {
        co_await detail::context_access::request_body_stream(request).discard(std::move(operation));
        co_return true;
    } catch (const std::system_error&) {
    } catch (const http_protocol_error&) {
    } catch (const inbound_buffer_limit_error&) {
    } catch (const http_content_codec_error&) {
    }
    // A cancelled read may be resumed, or the entire body already buffered.
    // Neither can revoke the close promised by this particular operation.
    detail::context_access::services(request).io().require_close_after_response();
    co_return false;
}

}  // namespace

task<bool> context_body::discard_or_close(operation_options operation) const {
    require_non_tunnel();
    return owner_->operation_scope().attach(discard_body_or_close_task(*owner_, std::move(operation)));
}

body_reader& context_body::stream() const {
    require_non_tunnel();
    return owner_->request_storage_.body_stream_.facade();
}

const http_header_block& context_body::trailers() const noexcept {
    if (const auto* block = owner_->runtime_services().io().request_trailers()) {
        return block->fields();
    }
    static const http_header_block empty;
    return empty;
}

std::optional<std::string_view> context_body::trailer(std::string_view name) const noexcept {
    const auto* block = owner_->runtime_services().io().request_trailers();
    return block != nullptr ? block->field(name) : std::nullopt;
}

http_unique_field_lookup context_body::unique_trailer(std::string_view name) const noexcept {
    http_unique_field_lookup result;
    for (const auto field : trailers()) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            result.add_occurrence(field.value());
            if (result.status_ == unique_lookup_status::repeated) {
                break;
            }
        }
    }
    return result;
}

}  // namespace ruvia
