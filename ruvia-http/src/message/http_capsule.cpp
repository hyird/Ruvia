#include "ruvia/http_capsule.h"

#include <algorithm>
#include <array>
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
// CONNECT-UDP context ID 0 (RFC 9298 section 5) as its one-byte variable-length integer.
constexpr std::array<std::byte, 1> udp_payload_context_id{std::byte{0}};
// Largest UDP payload: 65535 minus the 8-byte UDP header.
constexpr std::size_t max_udp_payload_size = 65527;
}  // namespace

// One DATAGRAM capsule (RFC 9297 section 3.5) whose value is `context_prefix`
// followed by the borrowed payload.
tl::expected<http_datagram_write_plan, http_datagram_error> http_datagram_session::plan_datagram_capsule(byte_view payload_value, byte_view context_prefix) noexcept {
    if (payload_value.size() > quic_varint_max - context_prefix.size()) {
        return tl::unexpected(http_datagram_error::payload_too_large);
    }
    http_datagram_write_plan plan;
    plan.payload_ = payload_value;
    const auto header = encode_http_capsule_header(plan.prefix_, http_datagram_capsule_type, context_prefix.size() + payload_value.size());
    if (!header) {
        return tl::unexpected(http_datagram_error::payload_too_large);
    }
    plan.prefix_size_ = *header;
    std::ranges::copy(context_prefix, plan.prefix_.data() + plan.prefix_size_);
    plan.prefix_size_ += context_prefix.size();
    return plan;
}

std::optional<bool> parse_http_capsule_protocol(std::string_view value) noexcept {
    detail::http_sf_parser parser{value};
    parser.spaces();
    detail::http_sf_value item;
    if (!parser.item(item, false) || !parser.parameters()) {
        return std::nullopt;
    }
    // RFC 9651 §4.2: only SP surrounds a top-level Item; OWS (with HTAB)
    // belongs between List and Dictionary members.
    parser.spaces();
    if (!parser.empty()) {
        return std::nullopt;
    }
    return item.boolean();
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
    header_size_ = 0;
    type_size_ = 0;
    context_id_size_ = 0;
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

http_capsule_decoder::step_outcome http_capsule_decoder::consume_header(byte_view& input, http_capsule_callback callback_value, void* context_value, bool one, http_capsule_retention retention, bool& completed) {
    header_[header_size_++] = input.front();
    input = input.subspan(1);
    if (type_size_ == 0) {
        const auto type = decode_quic_varint(byte_view(header_).first(header_size_));
        if (!type) {
            return step_outcome::continue_;
        }
        type_ = type->value_;
        type_size_ = type->encoded_bytes_;
    }
    const auto length = decode_quic_varint(byte_view(header_).subspan(type_size_, header_size_ - type_size_));
    if (!length) {
        return step_outcome::continue_;
    }
    remaining_ = length->value_;
    header_size_ = 0;
    type_size_ = 0;
    const bool kept_type = retention == http_capsule_retention::all || type_ == http_datagram_capsule_type;
    if (!kept_type) {
        // RFC 9297 section 3.2: drop and skip over it, at any length.
        mode_ = payload_mode::skip;
    } else if (retention == http_capsule_retention::udp_payloads && remaining_ != 0) {
        // RFC 9298 section 5: an unknown Context ID drops the
        // datagram, so the limits wait for the Context ID.
        mode_ = payload_mode::context_id;
        context_id_size_ = 0;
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
    context_id_[context_id_size_++] = input.front();
    input = input.subspan(1);
    --remaining_;
    const auto context_id = decode_quic_varint(byte_view(context_id_).first(context_id_size_));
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
    if (context_id_size_ + remaining_ > config_.max_capsule_bytes_) {
        return step_outcome::limit_exceeded;
    }
    mode_ = payload_mode::deliver;
    return finish_capsule_delivery(byte_view(context_id_).first(context_id_size_), !payload_, callback_value, context_value, one, completed);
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
            if (payload_ || header_size_ != 0) {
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
    if (mode == http_datagram_mode::raw) {
        return plan_datagram_capsule(payload_value, {});
    }
    if (payload_value.size() > max_udp_payload_size) {
        return tl::unexpected(http_datagram_error::payload_too_large);
    }
    return plan_datagram_capsule(payload_value, udp_payload_context_id);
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
