#include "ruvia/http1_message_body.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "fields/http_field_text.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_transfer_coding.h"

namespace ruvia {

namespace {

[[nodiscard]] http1_body_decode_error chunk_framing_error(http1_chunk_decode_error error) noexcept {
    switch (error) {
        case http1_chunk_decode_error::invalid_framing:
            return http1_body_decode_error::invalid_framing;
        case http1_chunk_decode_error::body_limit_exceeded:
            return http1_body_decode_error::body_limit_exceeded;
        case http1_chunk_decode_error::framing_limit_exceeded:
            return http1_body_decode_error::framing_limit_exceeded;
    }
    return http1_body_decode_error::invalid_framing;
}

}  // namespace

http_protocol_error make_http_protocol_error(http1_body_decode_error error) noexcept {
    switch (error) {
        case http1_body_decode_error::invalid_framing:
            return make_http_protocol_error(http1_chunk_decode_error::invalid_framing);
        case http1_body_decode_error::framing_limit_exceeded:
            return make_http_protocol_error(http1_chunk_decode_error::framing_limit_exceeded);
        case http1_body_decode_error::body_limit_exceeded:
            return make_http_protocol_error(http_request_body_failure::too_large);
        case http1_body_decode_error::invalid_transfer_coding:
            return make_http_protocol_error(http_content_decode_error::invalid_content, http_coding_field::transfer_encoding);
        case http1_body_decode_error::incomplete_body:
            return make_http_protocol_error(http_request_body_failure::incomplete);
    }
    return make_http_protocol_error(http1_chunk_decode_error::invalid_framing);
}

std::string_view http1_body_decode_error_message(http1_body_decode_error error) noexcept {
    switch (error) {
        case http1_body_decode_error::invalid_framing:
        case http1_body_decode_error::framing_limit_exceeded:
            return "invalid HTTP/1 response body framing";
        case http1_body_decode_error::body_limit_exceeded:
            return "HTTP/1 response body is too large";
        case http1_body_decode_error::invalid_transfer_coding:
            return "invalid HTTP/1 response transfer coding";
        case http1_body_decode_error::incomplete_body:
            return "incomplete HTTP/1 response body";
    }
    return "invalid HTTP/1 response body";
}

http1_body_decoder::http1_body_decoder(const http1_message_framing& framing, http1_body_decoder_options config) :
    framing_(framing),
    config_(config) {
    start();
}

void http1_body_decoder::start() {
    // Recreate a discarded transfer stack before resetting framing progress.
    const auto& codings = framing_.transfer_codings();
    if (!codings.empty()) {
        if (transfer_) {
            transfer_->reset();
        } else {
            transfer_.emplace(std::span<const http_content_coding>(codings.data(), codings.size()), config_.body_limit_);
        }
    }
    if (framing_.kind() == http1_framing_kind::chunked) {
        if (chunked_) {
            chunked_->reset();
        } else {
            chunked_.emplace(http1_chunked_body_decoder_options{.body_limit_ = config_.body_limit_, .obs_fold_ = config_.obs_fold_, .trailer_message_ = config_.trailer_message_});
        }
    }
    remaining_ = framing_.content_length();
    discard_content_ = false;
    eof_ = false;
    chunked_phase_ = chunked_phase_type::reading;
    transfer_phase_ = transfer_phase_type::needs_framed_input;
    state_ = codec_state::active;
}

void http1_body_decoder::reset() {
    start();
}

codec_state http1_body_decoder::state() const noexcept {
    return state_;
}

http_header_block http1_body_decoder::extract_trailers() & noexcept {
    return chunked_ ? chunked_->extract_trailers() : http_header_block{};
}

void http1_body_decoder::discard_content() noexcept {
    discard_content_ = true;
    transfer_.reset();
    transfer_phase_ = transfer_phase_type::needs_framed_input;
}

http1_body_decode_result http1_body_decoder::decode(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes) & {
    return run(available, scratch, max_output_bytes, false);
}

http1_body_decode_result http1_body_decoder::finish_input(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes) & {
    return run(available, scratch, max_output_bytes, true);
}

http1_body_decode_result http1_body_decoder::run(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes, bool eof) {
    if (max_output_bytes == 0) {
        throw std::invalid_argument("HTTP/1 body decoder output quota must be greater than zero");
    }
    if (state_ == codec_state::failed) {
        return http1_body_decode_result(0, http1_body_decode_failure(error_));
    }
    if (state_ == codec_state::finished) {
        return http1_body_decode_result(0, decode_complete{});
    }
    scratch = scratch.first((std::min)(scratch.size(), max_output_bytes));
    if (transfer_) {
        if (scratch.empty()) {
            throw std::invalid_argument("HTTP/1 body decoder scratch must be non-empty for transfer-coded content");
        }
        // Validate before committing EOF or a chunk prefix. The codec sees
        // only payload, not unread delimiters, trailers or a following head.
        if (detail::http_text_overlaps(available, std::string_view(scratch.data(), scratch.size()))) {
            throw std::invalid_argument("HTTP/1 body decoder input overlaps output");
        }
    }
    eof_ = eof_ || eof;
    try {
        return step(available, scratch, max_output_bytes, eof_);
    } catch (...) {
        // Transfer faults cannot report wire progress. A trailer allocation
        // failure instead leaves the chunk decoder ready to retry.
        if (transfer_ && transfer_->state() == codec_state::failed) {
            (void)fail(http1_body_decode_error::invalid_transfer_coding, 0);
        }
        throw;
    }
}

http1_body_decode_result http1_body_decoder::step(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes, bool eof) {
    if (!discard_content_ || chunked_) {
        return step_content(available, scratch, max_output_bytes, eof);
    }
    // Discard bypasses transfer decoding and publishes no output. One pull
    // consumes the entire available body prefix, regardless of output quota.
    const auto result = step_content(available, scratch, available.size(), eof);
    if (!result.holds<decode_output>()) {
        return result;
    }
    return step_content({}, scratch, max_output_bytes, eof).with_consumed_bytes(result.consumed_bytes());
}

http1_body_decode_result http1_body_decoder::step_content(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes, bool eof) {
    if (chunked_phase_ == chunked_phase_type::trailers_published) {
        // Retire the published trailer storage without touching input for a
        // following message.
        chunked_->retire_trailers();
        chunked_phase_ = chunked_phase_type::finished;
    }
    if (chunked_phase_ == chunked_phase_type::finished) {
        // The chunked framing is complete, so a coding it leaves unfinished is
        // a coding error, not missing input.
        return finish_transfer(0, scratch, http1_body_decode_error::invalid_transfer_coding);
    }
    // A full output step can leave inflate output buffered after consuming
    // all wire input. Drain it before asking framing or transport for more.
    if (transfer_ && transfer_phase_ == transfer_phase_type::drain_output) {
        const auto pending = drive_transfer({}, 0, scratch);
        if (!pending.holds<decode_need_input>()) {
            return pending;
        }
    }
    switch (framing_.kind()) {
        case http1_framing_kind::known_length:
            return step_known_length(available, max_output_bytes, eof);
        case http1_framing_kind::close_delimited:
            return step_close_delimited(available, scratch, max_output_bytes, eof);
        case http1_framing_kind::chunked:
            return step_chunked(available, scratch, max_output_bytes, eof);
        case http1_framing_kind::no_content:
            break;
    }
    return complete(0);
}

http1_body_decode_result http1_body_decoder::step_known_length(std::string_view available, std::size_t max_output_bytes, bool eof) {
    if (remaining_ == 0) {
        return complete(0);
    }
    if (available.empty()) {
        return need_input_or_incomplete(0, eof);
    }
    const auto output_length = (std::min)(available.size(), max_output_bytes);
    const auto taken = remaining_ < output_length ? static_cast<std::size_t>(remaining_) : output_length;
    remaining_ -= taken;
    return http1_body_decode_result(taken, decode_output(available.substr(0, taken)));
}

http1_body_decode_result http1_body_decoder::step_close_delimited(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes, bool eof) {
    if (!transfer_) {
        if (available.empty()) {
            return eof ? complete(0) : http1_body_decode_result(0, decode_need_input{});
        }
        const auto output_length = (std::min)(available.size(), max_output_bytes);
        return http1_body_decode_result(output_length, decode_output(available.substr(0, output_length)));
    }
    std::size_t consumed = 0;
    for (;;) {
        const auto rest = available.substr(consumed);
        if (transfer_phase_ == transfer_phase_type::ended) {
            // The connection close is the only valid framing end after the
            // transfer coding completed.
            if (!rest.empty()) {
                return fail(http1_body_decode_error::invalid_transfer_coding, consumed);
            }
            return eof ? complete(consumed) : http1_body_decode_result(consumed, decode_need_input{});
        }
        if (rest.empty()) {
            return eof ? finish_transfer(consumed, scratch, http1_body_decode_error::incomplete_body) : http1_body_decode_result(consumed, decode_need_input{});
        }
        const auto driven = drive_transfer(rest, consumed, scratch);
        const auto input_consumed = driven.consumed_bytes() - consumed;
        consumed += input_consumed;
        if (!driven.holds<decode_need_input>()) {
            return driven;
        }
        if (input_consumed == 0 && transfer_phase_ != transfer_phase_type::ended) {
            return need_input_or_incomplete(consumed, eof);
        }
    }
}

http1_body_decode_result http1_body_decoder::step_chunked(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes, bool eof) {
    std::size_t cursor = chunked_->begin_step(available);
    for (;;) {
        const auto pulled = chunked_->pull(available, cursor);
        if (const auto* error = std::get_if<http1_chunk_decode_error>(&pulled)) {
            return fail(chunk_framing_error(*error), cursor);
        }
        if (std::holds_alternative<decode_need_input>(pulled)) {
            return need_input_or_incomplete(cursor, eof);
        }
        if (const auto* const* completed_trailers = std::get_if<const http_header_block*>(&pulled)) {
            chunked_phase_ = chunked_phase_type::trailers_published;
            return http1_body_decode_result(cursor, http1_body_trailers(**completed_trailers));
        }
        const auto payload = std::get<decode_output>(pulled).text();
        if (!transfer_) {
            const auto taken = discard_content_ ? payload.size() : (std::min)(payload.size(), max_output_bytes);
            const auto body = payload.substr(0, taken);
            if (const auto delimiter_error = chunked_->commit_payload(available, cursor, taken)) {
                return fail(chunk_framing_error(*delimiter_error), cursor);
            }
            if (discard_content_) {
                continue;
            }
            return http1_body_decode_result(cursor, decode_output(body));
        }
        if (transfer_phase_ == transfer_phase_type::ended) {
            // Chunk data after the transfer coding completed belongs to no
            // coding; the finished stack would only repeat its end.
            return fail(http1_body_decode_error::invalid_transfer_coding, cursor);
        }
        const auto driven = drive_transfer(payload, cursor, scratch);
        if (driven.holds<http1_body_decode_failure>()) {
            return driven;
        }
        const auto payload_consumed = driven.consumed_bytes() - cursor;
        if (const auto delimiter_error = chunked_->commit_payload(available, cursor, payload_consumed)) {
            return fail(chunk_framing_error(*delimiter_error), cursor);
        }
        if (!driven.holds<decode_need_input>()) {
            return driven.with_consumed_bytes(cursor);
        }
        if (chunked_->has_remaining_payload() || cursor == available.size()) {
            return need_input_or_incomplete(cursor, eof);
        }
    }
}

http1_body_decode_result http1_body_decoder::drive_transfer(std::string_view input, std::size_t wire_prefix, std::span<char> scratch) {
    const auto decoded = transfer_->decode(input, scratch);
    const auto consumed = wire_prefix + decoded.consumed_bytes();
    if (const auto* output = decoded.get_if<decode_output>()) {
        return emit_transfer_output(consumed, output->text());
    }
    if (decoded.holds<decode_need_input>()) {
        transfer_phase_ = transfer_phase_type::needs_framed_input;
        return http1_body_decode_result(consumed, decode_need_input{});
    }
    if (decoded.holds<decode_complete>()) {
        transfer_phase_ = transfer_phase_type::ended;
        return http1_body_decode_result(consumed, decode_need_input{});
    }
    // The only remaining alternative is a data failure.
    const auto error = decoded.get_if<http_transfer_coding_decode_failure>()->error();
    return fail(error == http_content_decode_error::decoded_size_exceeded ? http1_body_decode_error::body_limit_exceeded : http1_body_decode_error::invalid_transfer_coding, consumed);
}

// Commits the framing end to the transfer decoder. `unfinished` is the error
// of a coding that the framing end leaves incomplete.
http1_body_decode_result http1_body_decoder::finish_transfer(std::size_t consumed, std::span<char> scratch, http1_body_decode_error unfinished) {
    if (!transfer_) {
        return complete(consumed);
    }
    // Buffered output drains before framing EOF is committed to the decoder.
    const auto drained = transfer_->decode({}, scratch);
    const auto decoded = drained.holds<decode_need_input>() ? transfer_->finish_input() : drained;
    if (const auto* output = decoded.get_if<decode_output>()) {
        return emit_transfer_output(consumed, output->text());
    }
    if (decoded.holds<decode_complete>()) {
        transfer_phase_ = transfer_phase_type::ended;
        return complete(consumed);
    }
    const auto* failure = decoded.get_if<http_transfer_coding_decode_failure>();
    return fail(failure != nullptr && failure->error() == http_content_decode_error::decoded_size_exceeded ? http1_body_decode_error::body_limit_exceeded : unfinished, consumed);
}

http1_body_decode_result http1_body_decoder::need_input_or_incomplete(std::size_t consumed, bool eof) noexcept {
    if (eof) {
        return fail(http1_body_decode_error::incomplete_body, consumed);
    }
    return http1_body_decode_result(consumed, decode_need_input{});
}

// Transfer output borrows scratch and must be drained before more framed input.
http1_body_decode_result http1_body_decoder::emit_transfer_output(std::size_t consumed, std::string_view bytes) noexcept {
    transfer_phase_ = transfer_phase_type::drain_output;
    return http1_body_decode_result(consumed, decode_output(bytes));
}

http1_body_decode_result http1_body_decoder::complete(std::size_t consumed) noexcept {
    state_ = codec_state::finished;
    return http1_body_decode_result(consumed, decode_complete{});
}

http1_body_decode_result http1_body_decoder::fail(http1_body_decode_error error, std::size_t consumed) noexcept {
    state_ = codec_state::failed;
    error_ = error;
    return http1_body_decode_result(consumed, http1_body_decode_failure(error));
}

}  // namespace ruvia
