#include "ruvia/http_transfer_coding.h"

#include <algorithm>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>

#include "http_compression_codec.h"
#include "http_field_text.h"
#include "ruvia/http_content_codec.h"

namespace ruvia {

struct http_transfer_coding_stack_decoder::impl_type final {
    impl_type(std::span<const http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory) :
        chain_(codings, {.max_decoded_bytes_ = decoded_limit.read_ceiling(), .memory_ = memory}, detail::http_decode_chain::input_kind::incremental) {}

    [[nodiscard]] http_transfer_coding_decode_result publish(http_transfer_coding_decode_result step) noexcept {
        if (const auto* failure = step.get_if<http_transfer_coding_decode_failure>()) {
            state_ = codec_state::failed;
            failure_ = failure->error();
        } else if (step.holds<decode_complete>()) {
            state_ = codec_state::finished;
        }
        return step;
    }

    [[nodiscard]] http_transfer_coding_decode_result terminal() const noexcept {
        if (state_ == codec_state::failed) {
            return {0, http_transfer_coding_decode_failure(failure_)};
        }
        return {0, decode_complete{}};
    }

    detail::http_decode_chain chain_;
    codec_state state_{codec_state::active};
    http_content_decode_error failure_{http_content_decode_error::invalid_content};
};

http_transfer_coding_stack_decoder::http_transfer_coding_stack_decoder(argument_list<http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory) {
    if (codings.empty() || codings.size() > max_content_codings) {
        throw std::invalid_argument("invalid transfer-coding stack length");
    }
    if (!std::ranges::all_of(codings, is_http_transfer_coding)) {
        throw std::invalid_argument("unsupported HTTP transfer coding");
    }
    impl_ = std::make_unique<impl_type>(codings.span(), decoded_limit, memory);
}

http_transfer_coding_stack_decoder::~http_transfer_coding_stack_decoder() = default;

http_transfer_coding_decode_result http_transfer_coding_stack_decoder::decode(std::string_view input, std::span<char> output_buffer) & {
    if (impl_->state_ != codec_state::active) {
        return impl_->terminal();
    }
    if (output_buffer.empty()) {
        throw std::invalid_argument("transfer-coding decode needs output space");
    }
    if (detail::http_text_overlaps(input, std::string_view(output_buffer.data(), output_buffer.size()))) {
        throw std::invalid_argument("transfer coding input overlaps output");
    }

    try {
        return impl_->publish(impl_->chain_.decode(input, output_buffer));
    } catch (...) {
        // A stage may have advanced without reporting wire progress.
        impl_->state_ = codec_state::failed;
        throw;
    }
}

codec_state http_transfer_coding_stack_decoder::state() const noexcept {
    return impl_->state_;
}

void http_transfer_coding_stack_decoder::reset() {
    impl_->state_ = codec_state::failed;
    impl_->failure_ = http_content_decode_error::invalid_content;
    impl_->chain_.reset();
    impl_->state_ = codec_state::active;
}

http_transfer_coding_decode_result http_transfer_coding_stack_decoder::finish_input() & noexcept {
    if (impl_->state_ != codec_state::active) {
        return impl_->terminal();
    }
    return impl_->publish(impl_->chain_.finish_input());
}

}  // namespace ruvia
