#include "ruvia/http_capsule.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <variant>

#include "fields/http_sf_parser.h"
#include "ruvia/quic_varint.h"

namespace ruvia {

namespace {
// Largest UDP payload: 65535 minus the 8-byte UDP header.
constexpr std::size_t max_udp_payload_size = 65527;
}  // namespace

std::optional<bool> parse_http_capsule_protocol(std::string_view value) noexcept {
    return detail::http_sf_parser(value).boolean_item();
}

std::optional<http_udp_datagram_view> decode_http_udp_datagram(byte_view input) noexcept {
    const auto id = decode_quic_varint(input);
    if (!id) {
        return std::nullopt;
    }
    return http_udp_datagram_view{id->value_, input.subspan(id->encoded_bytes_)};
}

tl::expected<std::size_t, http_capsule_codec_error> encode_http_udp_datagram_prefix(mutable_byte_view output, std::uint64_t context_id) noexcept {
    return encode_quic_varint(output, context_id);
}

tl::expected<std::size_t, http_capsule_codec_error> encode_http_capsule_header(mutable_byte_view output, std::uint64_t type, std::uint64_t length) noexcept {
    if (type > quic_varint_max || length > quic_varint_max) {
        return tl::unexpected(http_capsule_codec_error::value_out_of_range);
    }
    const auto type_size = quic_varint_size(type);
    const auto length_size = quic_varint_size(length);
    if (output.size() < type_size + length_size) {
        return tl::unexpected(http_capsule_codec_error::output_too_small);
    }
    (void)encode_quic_varint(output, type);
    (void)encode_quic_varint(output.subspan(type_size), length);
    return type_size + length_size;
}

http_capsule_decoder::http_capsule_decoder(http_capsule_options config) :
    config_(config) {
    if (config.max_capsule_bytes_ == 0 || config.max_capsule_bytes_ > quic_varint_max) {
        throw std::invalid_argument("invalid capsule byte limit");
    }
}

void http_capsule_decoder::reset() noexcept {
    buffered_ = 0;
    have_type_ = false;
    type_ = 0;
    remaining_ = 0;
    mode_ = payload_mode::deliver;
    payload_ = false;
    state_ = codec_state::active;
}

http_capsule_feed_result http_capsule_decoder::feed(byte_view input, http_stream_end end_stream, http_capsule_callback callback_value, void* context_value, http_capsule_retention retention) & {
    return feed_impl(input, end_stream, callback_value, context_value, false, retention);
}

http_capsule_feed_result http_capsule_decoder::feed_one(byte_view input, http_stream_end end_stream, http_capsule_callback callback_value, void* context_value, http_capsule_retention retention) & {
    return feed_impl(input, end_stream, callback_value, context_value, true, retention);
}

http_capsule_decoder::step_outcome http_capsule_decoder::finish_capsule_delivery(byte_view part, bool end_capsule, http_capsule_callback callback_value, void* context_value, bool one, bool& completed) {
    if (callback_value) {
        callback_value(context_value, {type_, part, end_capsule});
    }
    if (!end_capsule) {
        return step_outcome::continue_;
    }
    completed = true;
    return one ? step_outcome::stop_boundary : step_outcome::continue_;
}

// Type, length and Context ID never overlap. Borrow contiguous wire bytes;
// retain only a split integer, never crossing the current capsule boundary.
byte_view http_capsule_decoder::take_integer(byte_view& input, std::uint64_t limit) noexcept {
    const auto width = detail::quic_varint_width(buffered_ ? partial_[0] : input.front());
    const auto needed = static_cast<std::size_t>((std::min<std::uint64_t>)(width - buffered_, limit));
    const auto count = (std::min)(needed, input.size());
    const auto part = input.first(count);
    input = input.subspan(count);
    if (!buffered_ && count == needed) {
        return part;
    }
    std::ranges::copy(part, partial_.begin() + buffered_);
    const auto total = buffered_ + count;
    buffered_ = count == needed ? 0 : static_cast<std::uint8_t>(total);
    return byte_view(partial_).first(total);
}

http_capsule_decoder::step_outcome http_capsule_decoder::consume_header(byte_view& input, http_capsule_callback callback_value, void* context_value, bool one, http_capsule_retention retention, bool& completed) {
    const auto integer = decode_quic_varint(take_integer(input, quic_varint_max));
    if (!integer) {
        return step_outcome::continue_;
    }
    if (!have_type_) {
        type_ = integer->value_;
        have_type_ = true;
        return step_outcome::continue_;
    }
    remaining_ = integer->value_;
    have_type_ = false;
    const bool kept_type = retention == http_capsule_retention::all || type_ == http_datagram_capsule_type;
    if (!kept_type) {
        // RFC 9297 section 3.2: drop and skip over it, at any length.
        mode_ = payload_mode::skip;
    } else if (retention == http_capsule_retention::udp_payloads && remaining_ != 0) {
        // RFC 9298 section 5: an unknown Context ID drops the
        // datagram, so the limits wait for the Context ID.
        mode_ = payload_mode::context_id;
    } else if (remaining_ > config_.max_capsule_bytes_) {
        return step_outcome::limit_exceeded;
    } else {
        mode_ = payload_mode::deliver;
    }
    payload_ = remaining_ != 0;
    if (!payload_ && kept_type) {
        return finish_capsule_delivery({}, true, callback_value, context_value, one, completed);
    }
    return step_outcome::continue_;
}

http_capsule_decoder::step_outcome http_capsule_decoder::consume_context_id(byte_view& input, http_capsule_callback callback_value, void* context_value, bool one, http_capsule_retention retention, bool& completed) {
    const auto before = input.size();
    const auto prefix = take_integer(input, remaining_);
    remaining_ -= before - input.size();
    const auto context_id = decode_quic_varint(prefix);
    if (!context_id && remaining_ != 0) {
        return step_outcome::continue_;
    }
    payload_ = remaining_ != 0;
    if (retention == http_capsule_retention::udp_payloads && context_id) {
        if (context_id->value_ != 0) {
            mode_ = payload_mode::skip;
            return step_outcome::continue_;
        }
        // RFC 9298 §5: the UDP limit excludes the variable-width Context ID.
        // Fail before the reader buffers any part of an unusable datagram.
        if (remaining_ > max_udp_payload_size) {
            return step_outcome::limit_exceeded;
        }
    }
    // The completion call keeps this DATAGRAM; include the prefix
    // buffered while the retention decision was pending.
    if (prefix.size() + remaining_ > config_.max_capsule_bytes_) {
        return step_outcome::limit_exceeded;
    }
    mode_ = payload_mode::deliver;
    return finish_capsule_delivery(prefix, !payload_, callback_value, context_value, one, completed);
}

http_capsule_decoder::step_outcome http_capsule_decoder::deliver_payload(byte_view& input, http_capsule_callback callback_value, void* context_value, bool one, bool& completed) {
    const auto count = static_cast<std::size_t>((std::min<std::uint64_t>)(input.size(), remaining_));
    const auto part = input.first(count);
    input = input.subspan(count);
    remaining_ -= count;
    payload_ = remaining_ != 0;
    if (mode_ == payload_mode::skip) {
        return step_outcome::continue_;
    }
    return finish_capsule_delivery(part, !payload_, callback_value, context_value, one, completed);
}

http_capsule_feed_result http_capsule_decoder::feed_impl(byte_view input, http_stream_end end_stream, http_capsule_callback callback_value, void* context_value, bool one, http_capsule_retention retention) {
    if (end_stream != http_stream_end::keep_open && end_stream != http_stream_end::end_stream) {
        throw std::invalid_argument("invalid HTTP stream end flag");
    }
    if (retention != http_capsule_retention::all && retention != http_capsule_retention::datagrams && retention != http_capsule_retention::udp_payloads) {
        throw std::invalid_argument("invalid HTTP capsule retention");
    }
    const bool fin = http_stream_ends(end_stream);
    if (feeding_) {
        throw std::logic_error("recursive capsule feed");
    }
    if (state_ == codec_state::failed) {
        return http_capsule_feed_result(0, http_capsule_decode_failure(error_));
    }
    if (state_ == codec_state::finished) {
        return http_capsule_feed_result(0, decode_complete{});
    }
    struct feeding_guard final {
        bool& value_;
        explicit feeding_guard(bool& value) noexcept :
            value_(value) {
            value_ = true;
        }
        ~feeding_guard() {
            value_ = false;
        }
    } feeding_scope(feeding_);
    const auto initial_size = input.size();
    bool completed{};
    const auto fail = [&](http_capsule_decode_error error) noexcept {
        error_ = error;
        state_ = codec_state::failed;
        return http_capsule_feed_result(initial_size - input.size(), http_capsule_decode_failure(error));
    };
    try {
        while (!input.empty()) {
            const auto outcome = !payload_
                ? consume_header(input, callback_value, context_value, one, retention, completed)
                : (mode_ == payload_mode::context_id ? consume_context_id(input, callback_value, context_value, one, retention, completed) : deliver_payload(input, callback_value, context_value, one, completed));
            if (outcome == step_outcome::limit_exceeded) {
                return fail(http_capsule_decode_error::limit_exceeded);
            }
            if (outcome == step_outcome::stop_boundary) {
                break;
            }
        }
        const auto consumed = initial_size - input.size();
        if (fin && input.empty()) {
            if (payload_ || have_type_ || buffered_ != 0) {
                return fail(http_capsule_decode_error::truncated);
            }
            state_ = codec_state::finished;
        }
        if (one && completed) {
            return http_capsule_feed_result(consumed, http_capsule_boundary{});
        }
        if (state_ == codec_state::finished) {
            return http_capsule_feed_result(consumed, decode_complete{});
        }
        return http_capsule_feed_result(consumed, decode_need_input{});
    } catch (...) {
        error_ = http_capsule_decode_error::callback_failed;
        state_ = codec_state::failed;
        throw;
    }
}

tl::expected<http_datagram_write_plan, http_datagram_error> http_datagram_session::prepare_datagram(http_datagram_mode mode, byte_view payload_value) const noexcept {
    if (mode != http_datagram_mode::raw && mode != http_datagram_mode::connect_udp) {
        return tl::unexpected(http_datagram_error::invalid_mode);
    }
    if (!send_open_) {
        return tl::unexpected(http_datagram_error::send_closed);
    }
    const bool udp = mode == http_datagram_mode::connect_udp;
    if (udp && payload_value.size() > max_udp_payload_size) {
        return tl::unexpected(http_datagram_error::payload_too_large);
    }
    http_datagram_write_plan plan;
    const auto header = encode_http_capsule_header(plan.prefix_, http_datagram_capsule_type, payload_value.size() + (udp ? 1U : 0U));
    if (!header) {
        return tl::unexpected(http_datagram_error::payload_too_large);
    }
    plan.prefix_size_ = static_cast<std::uint8_t>(*header);
    if (udp) {
        plan.prefix_[plan.prefix_size_++] = std::byte{0};  // RFC 9298 §5: Context ID 0.
    }
    plan.payload_ = payload_value;
    return plan;
}

tl::expected<std::optional<byte_view>, http_datagram_error> http_datagram_session::receive_datagram(http_datagram_mode mode, byte_view input) const noexcept {
    if (mode != http_datagram_mode::raw && mode != http_datagram_mode::connect_udp) {
        return tl::unexpected(http_datagram_error::invalid_mode);
    }
    if (!receive_open_) {
        return std::optional<byte_view>{};
    }
    if (mode == http_datagram_mode::raw) {
        return std::optional<byte_view>(input);
    }
    const auto udp = decode_http_udp_datagram(input);
    if (!udp.has_value()) {
        return tl::unexpected(http_datagram_error::malformed);
    }
    if (udp->context_id_ != 0) {
        return std::optional<byte_view>{};
    }
    if (udp->payload_.size() > max_udp_payload_size) {
        return tl::unexpected(http_datagram_error::payload_too_large);
    }
    return std::optional<byte_view>(udp->payload_);
}

}  // namespace ruvia
