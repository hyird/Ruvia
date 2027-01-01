#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <forward_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "client/response/http_client_response_state.h"
#include "context/context_access.h"
#include "context/inline_storage.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/http_digest_fields.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_headers.h"
#include "ruvia/http_status.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"

namespace ruvia {

// RFC 9110 §7.6.3: identify the received protocol, not the next hop.
// A pseudonym avoids publishing the gateway's internal hostname or port.
std::string_view detail::http_gateway_via(http_protocol_version received) noexcept {
    switch (received) {
        case http_protocol_version::http10:
            return "1.0 ruvia";
        case http_protocol_version::http11:
            return "1.1 ruvia";
        case http_protocol_version::http2:
            return "2.0 ruvia";
        case http_protocol_version::http3:
            return "3.0 ruvia";
    }
    std::terminate();
}

namespace {

detail::http_client_response_state& require_response_body_state(detail::http_client_response_state* state_value) {
    if (state_value == nullptr) {
        throw std::logic_error("response owner has moved");
    }
    state_value->require_owner_worker("HTTP response requires its owner worker");
    return *state_value;
}

enum class forwarded_body_change : std::uint8_t {
    unchanged,
    decoded,
    shortened,
    content_suppressed,
    representation_missing,
};

[[nodiscard]] forwarded_body_change forwarded_body_changes(const detail::http_client_response_state& state, const detail::http_client_forwarded_response& output) noexcept {
    if (state.body_.consumed_bytes_ != 0) {
        return forwarded_body_change::shortened;
    }
    if (state.flags_.body_decoded_) {
        return forwarded_body_change::decoded;
    }
    const bool upstream_head = state.head_.request_method_ == http_known_method::head;
    const bool downstream_head = output.request_method_ == http_known_method::head;
    if (upstream_head != downstream_head && state.head_.content_length_ != 0 &&
        plan_http_response_body(http_known_method::get, state.head_.status_.status()).status_allows_body()) {
        return downstream_head ? forwarded_body_change::content_suppressed : forwarded_body_change::representation_missing;
    }
    return forwarded_body_change::unchanged;
}

[[nodiscard]] bool describes_original_bytes(std::string_view name, forwarded_body_change change) noexcept {
    if (change == forwarded_body_change::unchanged) {
        return false;
    }
    // HEAD may send no content while retaining the selected representation
    // (RFC 9530 §§2–3, Appendix B.2).
    const auto scope = detail::http_digest_field(name);
    if (scope == detail::http_digest_scope::content) {
        return change != forwarded_body_change::representation_missing;
    }
    return change != forwarded_body_change::content_suppressed &&
        (scope == detail::http_digest_scope::representation || (change != forwarded_body_change::decoded && http_ascii_equals_ignore_case(name, "ETag")));
}

// Trailer names describe the outgoing trailer section. Reannounce only the
// names that can survive forwarding, leaving the writer to drop the field
// when the selected framing cannot carry trailers (RFC 9110 §6.6.2, §7.6.1).
void announce_forwarded_trailers(detail::inline_http_header_views<>& headers, std::string_view value, const http_connection_nominated_fields& nominated, forwarded_body_change change, std::forward_list<std::string>& rewritten) {
    std::string_view prefix;
    std::string filtered;
    bool gap = false;
    bool valid = true;
    http_visit_comma_separated_quoted_field_items(value, [&](std::string_view name) {
        if (name.empty() || is_http_hop_by_hop_trailer_field(name, nominated) || is_forbidden_http_response_trailer_field_name(name) || describes_original_bytes(name, change)) {
            gap = !prefix.empty();
        } else if (!is_valid_http_header_name(name)) {
            valid = false;
        } else if (prefix.empty()) {
            prefix = name;
        } else if (gap) {
            if (filtered.empty()) {
                filtered.assign(prefix);
            }
            filtered.append(", ").append(name);
        } else {
            prefix = value.substr(static_cast<std::size_t>(prefix.data() - value.data()), static_cast<std::size_t>(name.data() + name.size() - prefix.data()));
        }
        return valid;
    });
    if (valid && !prefix.empty()) {
        if (!filtered.empty()) {
            prefix = rewritten.emplace_front(std::move(filtered));
        }
        headers.push_back({"trailer", prefix});
    }
}

void prepare_forwarded_response_head(const detail::http_client_response_state& state, const detail::http_client_forwarded_response& output, forwarded_body_change change) {
    const auto status = state.head_.status_.status();
    const auto body_plan = plan_http_response_body(output.request_method_, status);
    const auto& fields = state.head_.headers_;
    if (change == forwarded_body_change::shortened || change == forwarded_body_change::representation_missing) {
        if (status == http_status::partial_content) {
            throw std::logic_error("cannot forward an incomplete 206 response with its original range metadata");
        }
        // Neither an arbitrary suffix nor an empty replacement for a HEAD
        // representation is a complete coded stream (RFC 9110 §8.4).
        const auto coding = parse_http_content_coding_headers(fields);
        if (coding.invalid() || coding.unsupported() || !coding.codings().empty()) {
            throw std::logic_error("cannot forward an incomplete HTTP response with its original Content-Encoding");
        }
    }
    // RFC 9110 §7.7: forwarding only the unread suffix also changes the content.
    if (!body_plan.body_suppressed() && (change == forwarded_body_change::decoded || change == forwarded_body_change::shortened) &&
        (state.flags_.taken_headers_no_transform_ || has_http_cache_no_transform(fields))) {
        if (change == forwarded_body_change::shortened) {
            throw std::logic_error("cannot forward a partially consumed HTTP response with Cache-Control: no-transform");
        }
        throw std::logic_error("cannot forward decoded HTTP response content with Cache-Control: no-transform; repeat the upstream request with decode_content_ = false");
    }
    auto& head = detail::context_access::stream_head(output.context_);
    const auto nominated = parse_http_connection_nominated_fields(fields);
    if (nominated.status() != http_connection_fields_status::valid) {
        throw detail::client_failure_exception(make_error_code(http_client_errc::protocol_error), "invalid or oversized HTTP response Connection field");
    }
    detail::inline_http_header_views<> forwarded(fields.size() + 1);
    // The batch borrows every rewritten line, including inline string bytes.
    std::forward_list<std::string> rewritten;
    bool saw_content_length = false;
    bool saw_transfer_encoding = false;
    bool saw_date = false;
    for (const auto field : fields) {
        const auto name = field.name();
        if (name.size() == std::string_view("content-length").size() && http_ascii_equals_ignore_case(name, "content-length")) {
            saw_content_length = true;
            continue;
        }
        if (name.size() == std::string_view("transfer-encoding").size() && http_ascii_equals_ignore_case(name, "transfer-encoding")) {
            saw_transfer_encoding = true;
        }
        if (http_ascii_equals_ignore_case(name, "trailer")) {
            if (!nominated.contains(name)) {
                announce_forwarded_trailers(forwarded, field.value(), nominated, change, rewritten);
            }
            continue;
        }
        // RFC 7239 §4 and RFC 8470 §5.1 prohibit these fields in responses.
        if (!is_http_hop_by_hop_or_nominated_field(name, nominated) && !http_ascii_equals_ignore_case(name, "forwarded") && !http_ascii_equals_ignore_case(name, "early-data") && !describes_original_bytes(name, change)) {
            auto value = field.value();
            // Content codings are part of the representation, so the wire
            // validator cannot remain strong after decoding (RFC 9110 §8.8.3.3).
            if (change == forwarded_body_change::decoded && http_ascii_equals_ignore_case(name, "etag") && is_strong_http_entity_tag(http_trim_ows(value))) {
                value = rewritten.emplace_front(weaken_http_etag(value));
            }
            saw_date = saw_date || http_ascii_equals_ignore_case(name, "date");
            forwarded.push_back({name, value});
        }
    }
    std::optional<std::uint64_t> length;
    if (body_plan.explicit_content_length_allowed()) {
        if (state.head_.request_method_ == http_known_method::head && !body_plan.body_suppressed()) {
            // A HEAD's representation length is not a body available to forward.
            length = 0;
        } else if (state.head_.content_length_ && saw_content_length &&
            !saw_transfer_encoding &&
            !is_http_hop_by_hop_or_nominated_field("content-length", nominated) &&
            (state.head_.framing_ == http_client_response_framing::fixed_length || state.head_.framing_ == http_client_response_framing::none || state.head_.framing_ == http_client_response_framing::stream)) {
            // Raw wire length survives decoding in state, but not in normalized
            // fields. Only an unchanged representation has a usable length.
            length = *state.head_.content_length_ - (std::min)(*state.head_.content_length_, state.body_.consumed_bytes_);
        }
        if (output.protocol_version_ == http_protocol_version::http11 &&
            (!state.head_.trailers_.empty() || (state.head_.framing_ == http_client_response_framing::stream && !state.receive_complete()))) {
            // Multiplexed streams may still deliver unannounced trailing fields.
            // HTTP/1.1 needs chunked to preserve them without buffering the body.
            length.reset();
        }
    }
    std::array<char, max_decimal_size> digits;
    if (length) {
        forwarded.push_back({"content-length", format_decimal(digits, *length)});
    }
    forwarded.push_back({"Via", detail::http_gateway_via(state.head_.protocol_version_)});
    auto staged = detail::http_response_header_batch_access::forwarded_fields(head.headers(), forwarded.view());
    // RFC 9110 §6.6.1: a missing Date denotes receipt of the upstream
    // response, not the later instant at which the downstream head commits.
    if (!saw_date && state.head_.received_at_ != std::time_t{-1}) {
        if (const auto date = format_http_date(state.head_.received_at_)) {
            staged.header("Date", std::string_view(date->data(), date->size()));
        }
    }
    head.status(status);
    head.commit_headers(std::move(staged));
}

// finish() copies the selected fields before returning its cold task.
task<void> finish_forwarded_response(detail::response_stream_channel& writer, const detail::http_client_response_state& state, forwarded_body_change change, const operation_steps& steps) {
    if (state.head_.trailers_.empty()) {
        return writer.finish({}, state.downstream_step(steps));
    }
    detail::inline_http_header_views trailers(state.head_.trailers_.size());
    std::string weak_etag;
    const auto nominated = parse_http_connection_nominated_fields(state.head_.headers_);
    if (nominated.status() != http_connection_fields_status::valid) {
        throw detail::client_failure_exception(make_error_code(http_client_errc::protocol_error), "invalid or oversized HTTP response Connection field");
    }
    const bool decoded = change == forwarded_body_change::decoded;
    const auto etag = decoded ? find_unique_http_header(state.head_.trailers_, "etag") : http_unique_field_lookup{};
    for (const auto& field : state.head_.trailers_) {
        if (is_http_hop_by_hop_trailer_field(field.name(), nominated) || describes_original_bytes(field.name(), change)) {
            continue;
        }
        if (decoded && http_ascii_equals_ignore_case(field.name(), "etag")) {
            // One scratch string owns the singleton tag until finish() copies it.
            if (etag.status_ != unique_lookup_status::found) {
                continue;
            }
            if (is_strong_http_entity_tag(http_trim_ows(field.value()))) {
                weak_etag = weaken_http_etag(field.value());
                trailers.push_back({field.name(), weak_etag});
                continue;
            }
        }
        trailers.push_back(http_header_view::forward(field.name(), field.value()));
    }
    return writer.finish(trailers.view(), state.downstream_step(steps));
}

// Each frame binds one scope. The destination frame also pins response storage
// while its source-bound consumer commits headers, writes and finishes.
task<tl::expected<void, http_client_failure>> pipe_response_in_destination([[maybe_unused]] http_client_response response, task<tl::expected<void, http_client_failure>> source) {
    co_return co_await std::move(source);
}

}  // namespace

namespace detail {

template <>
task<tl::expected<void, http_client_failure>> http_client_response_state::consume_body<void>(operation_options operation, http_client_response_output output) {
    auto& state_value = *this;
    auto activity = acquire_lane(state_value.flags_.body_operation_active_, "HTTP client response body operation is already active");
    const operation_steps steps(operation);
    auto change = forwarded_body_change::unchanged;
    bool forwarded_head = false;
    // A terminal source failure (including a stored exception) cannot
    // become a clean EOF when the handler returns. A local read interrupt
    // can still resume a body-only pipe.
    const auto abort_if_terminal = [&] {
        if (forwarded_head || (!output.forwarded_ && (state_value.failure_ || state_value.flags_.pool_closed_))) {
            streaming_access::abort_committed(output.writer_);
        }
    };
    const auto require_source = [&state_value] {
        state_value.rethrow_response_failure();
        if (state_value.flags_.pool_closed_) {
            throw state_value.make_response_error(make_error_code(http_client_errc::closing), "HTTP response body forwarding failed");
        }
    };
    try {
        const http_client_operation_interruption interruption(state_value, http_client_operation_lane::read, operation);
        if (output.forwarded_) {
            state_value.throw_if_read_interrupted();
            state_value.release_consumed_body_prefix();
            // Capture application consumption before any downstream writes advance
            // the shared cursor. The trailers use the same decision as the head.
            change = forwarded_body_changes(state_value, *output.forwarded_);
            auto prepare = [&] {
                require_source();
                prepare_forwarded_response_head(state_value, *output.forwarded_, change);
            };
            try {
                if (!co_await output.writer_.commit<response_stream_writer>(state_value.downstream_step(steps), function_ref<void()>(prepare))) {
                    co_return tl::expected<void, http_client_failure>{};
                }
                forwarded_head = true;
            } catch (...) {
                state_value.rethrow_downstream_failure(steps);
            }
        }
        for (;;) {
            // A forward is bounded as a whole: its bound also ends it between
            // chunks that are already buffered.
            state_value.throw_if_read_interrupted();
            // A pipe commits its cursor only after the downstream write succeeds.
            promote_pending_body();
            while (state_value.awaiting_body_delivery()) {
                co_await state_value.body_signal_.wait();
                state_value.throw_if_read_interrupted();
                promote_pending_body();
            }
            const auto buffered = state_value.buffered_body();
            if (state_value.body_.offset_ == buffered.size()) {
                require_source();
                state_value.discard_response_body();
                if (output.forwarded_) {
                    try {
                        co_await finish_forwarded_response(output.writer_, state_value, change, steps);
                    } catch (...) {
                        state_value.rethrow_downstream_failure(steps);
                    }
                }
                co_return tl::expected<void, http_client_failure>{};
            }
            const auto chunk = buffered.substr(state_value.body_.offset_);
            try {
                co_await streaming_access::write_borrowed(output.writer_, chunk, state_value.downstream_step(steps));
            } catch (...) {
                state_value.rethrow_downstream_failure(steps);
            }
            state_value.body_.offset_ += chunk.size();
            state_value.body_.consumed_bytes_ = saturating_add(state_value.body_.consumed_bytes_, static_cast<std::uint64_t>(chunk.size()));
        }
    } catch (client_failure_exception& error) {
        abort_if_terminal();
        co_return tl::unexpected(std::move(error).take_failure());
    } catch (...) {
        abort_if_terminal();
        throw;
    }
}

}  // namespace detail

task<tl::expected<void, http_client_failure>> http_client_response_body::pipe_to(response_stream_writer& output, operation_options operation) & {
    auto& state_value = require_response_body_state(state_);
    auto& channel = detail::streaming_access::channel(output);
    auto& destination = detail::streaming_access::capability_scope(channel);
    if (!state_value.body_operation_scope_.active() || !destination.active()) {
        throw std::logic_error("HTTP response pipe_to scope is closed");
    }
    auto source = state_value.body_operation_scope_.attach(state_value.consume_body<void>(std::move(operation), {channel}));
    return destination.attach(pipe_response_in_destination(http_client_response(&state_value), std::move(source)));
}

http_client_response::pipe_destination::pipe_destination(stream_context& stream) noexcept :
    stream_(stream),
    scope_(detail::context_access::capability_scope(stream)) {}

http_client_response::pipe_destination::pipe_destination(request_stream& stream) noexcept :
    stream_(stream.context_),
    scope_(stream.operation_scope_) {}

task<tl::expected<void, http_client_failure>> http_client_response::pipe_to(stream_context& output, operation_options operation) & {
    return pipe_to_destination(pipe_destination(output), std::move(operation));
}

task<tl::expected<void, http_client_failure>> http_client_response::pipe_to(request_stream& output, operation_options operation) & {
    return pipe_to_destination(pipe_destination(output), std::move(operation));
}

task<tl::expected<void, http_client_failure>> http_client_response::pipe_to_destination(pipe_destination destination, operation_options operation) {
    if (state_ == nullptr) {
        throw std::logic_error("response owner has moved");
    }
    state_->require_owner_worker("HTTP response requires its owner worker");
    if (!state_->body_operation_scope_.active() || !destination.scope_.active()) {
        throw std::logic_error("HTTP response pipe_to scope is closed");
    }
    auto& output = destination.stream_;
    detail::http_client_response_output target{
        detail::context_access::stage_stream_head(output, {}), detail::http_client_forwarded_response{detail::context_access::middleware(output), output.request().known_method(), output.request().protocol_version()}
    };
    auto source = state_->body_operation_scope_.attach(state_->consume_body<void>(std::move(operation), target));
    return destination.scope_.attach(pipe_response_in_destination(http_client_response(state_), std::move(source)));
}

}  // namespace ruvia
