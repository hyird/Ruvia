#include "ruvia/http_transfer_coding.h"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

#include "http_compression_codec.h"
#include "http_field_text.h"
#include "ruvia/http_content_codec.h"

namespace ruvia {

namespace {

constexpr std::size_t transfer_coding_scratch_bytes = 4096;

struct transfer_coding_edge final {
    // Only pending_ names initialized bytes in this scratch buffer.
    std::array<char, transfer_coding_scratch_bytes> scratch_;
    std::string_view pending_{};
};

[[nodiscard]] http_content_coding checked_transfer_coding(http_content_coding coding) {
    if (!is_http_transfer_coding(coding)) {
        throw std::invalid_argument("unsupported HTTP transfer coding");
    }
    return coding;
}

}  // namespace

struct http_transfer_coding_stack_decoder::impl_type final {
    impl_type(std::span<const http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory) :
        stage_count_(codings.size()) {
        std::size_t index = 0;
        for (auto coding = codings.rbegin(); coding != codings.rend(); ++coding) {
            stages_[index++].emplace(checked_transfer_coding(*coding), http_content_decode_options{.max_decoded_bytes_ = decoded_limit.read_ceiling(), .memory_ = memory});
        }
        if (stage_count_ > 1) {
            edges_ = std::make_unique_for_overwrite<transfer_coding_edge[]>(stage_count_ - 1);
        }
    }

    [[nodiscard]] bool finished() const noexcept {
        for (std::size_t index = 0; index < stage_count_; ++index) {
            if (stages_[index]->state() != decoder_state::finished || (index + 1 < stage_count_ && !edges_[index].pending_.empty())) {
                return false;
            }
        }
        return true;
    }

    std::array<std::optional<detail::http_content_decoder_stream>, max_content_codings> stages_{};
    std::size_t stage_count_{0};
    // Each inter-stage edge owns one buffer; the last stage writes directly
    // to the caller. Neither the edges nor their views move after construction.
    std::unique_ptr<transfer_coding_edge[]> edges_;
    std::optional<http_content_decode_error> failure_;
};

http_transfer_coding_stack_decoder::http_transfer_coding_stack_decoder(std::span<const http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory) {
    if (codings.empty() || codings.size() > max_content_codings) {
        throw std::invalid_argument("invalid transfer-coding stack length");
    }
    impl_ = std::make_unique<impl_type>(codings, decoded_limit, memory);
}

http_transfer_coding_stack_decoder::~http_transfer_coding_stack_decoder() = default;

http_transfer_coding_decode_result http_transfer_coding_stack_decoder::decode(std::string_view input, std::span<char> output_buffer) & {
    const auto failed = [this](std::size_t consumed) {
        return http_transfer_coding_decode_result(consumed, http_transfer_coding_decode_failure(*impl_->failure_));
    };
    if (impl_->failure_.has_value()) {
        return failed(0);
    }
    if (impl_->finished()) {
        return http_transfer_coding_decode_result(0, decode_complete{});
    }
    if (output_buffer.empty()) {
        throw std::invalid_argument("transfer-coding decode needs output space");
    }
    if (detail::http_text_overlaps(input, std::string_view(output_buffer.data(), output_buffer.size()))) {
        throw std::invalid_argument("transfer coding input overlaps output");
    }

    std::size_t wire_consumed = 0;
    for (;;) {
        bool progressed = false;
        for (std::size_t index = 0; index < impl_->stage_count_; ++index) {
            auto& stage = *impl_->stages_[index];
            auto* const next = index + 1 < impl_->stage_count_ ? &impl_->edges_[index] : nullptr;
            if (next != nullptr && !next->pending_.empty()) {
                continue;
            }
            auto* const previous = index == 0 ? nullptr : &impl_->edges_[index - 1];
            const auto layer_input = previous == nullptr ? input.substr(wire_consumed) : previous->pending_;
            if (stage.state() == decoder_state::finished) {
                if (!layer_input.empty()) {
                    impl_->failure_ = http_content_decode_error::invalid_content;
                    return failed(wire_consumed);
                }
                continue;
            }
            const auto output = next == nullptr ? output_buffer : std::span<char>(next->scratch_);
            const auto decoded = [&] {
                try {
                    return stage.decode(layer_input, output);
                } catch (...) {
                    // A stage may have advanced without reporting wire progress.
                    impl_->failure_ = http_content_decode_error::invalid_content;
                    throw;
                }
            }();
            const auto consumed = decoded.consumed_bytes();
            if (previous == nullptr) {
                wire_consumed += consumed;
            } else {
                previous->pending_.remove_prefix(consumed);
            }
            progressed = progressed || consumed != 0;
            if (const auto* bytes = decoded.get_if<decode_output>()) {
                progressed = true;
                if (next == nullptr) {
                    return http_transfer_coding_decode_result(wire_consumed, decode_output(bytes->bytes()));
                }
                next->pending_ = bytes->bytes();
                continue;
            }
            if (const auto* protocol_failure = decoded.get_if<http_transfer_coding_decode_failure>()) {
                impl_->failure_ = protocol_failure->error();
                return failed(wire_consumed);
            }
            if (decoded.holds<decode_complete>()) {
                progressed = true;
            }
        }

        if (impl_->finished()) {
            return http_transfer_coding_decode_result(wire_consumed, decode_complete{});
        }
        if (!progressed) {
            return http_transfer_coding_decode_result(wire_consumed, decode_need_input{});
        }
    }
}

decoder_state http_transfer_coding_stack_decoder::state() const noexcept {
    if (impl_->failure_.has_value()) {
        return decoder_state::failed;
    }
    return impl_->finished() ? decoder_state::finished : decoder_state::active;
}

void http_transfer_coding_stack_decoder::reset() {
    // Keep the decoder failed until every stage resets cleanly.
    impl_->failure_ = http_content_decode_error::invalid_content;
    for (std::size_t index = 0; index < impl_->stage_count_; ++index) {
        impl_->stages_[index]->reset();
        if (index + 1 < impl_->stage_count_) {
            impl_->edges_[index].pending_ = {};
        }
    }
    impl_->failure_.reset();
}

http_transfer_coding_decode_result http_transfer_coding_stack_decoder::finish_input() & noexcept {
    if (impl_->failure_.has_value()) {
        return http_transfer_coding_decode_result(0, http_transfer_coding_decode_failure(*impl_->failure_));
    }
    const bool wire_received_input = impl_->stages_[0]->received_input();
    for (std::size_t index = 0; index < impl_->stage_count_; ++index) {
        auto& stage = *impl_->stages_[index];
        if (index + 1 < impl_->stage_count_ && !impl_->edges_[index].pending_.empty()) {
            return http_transfer_coding_decode_result(0, decode_need_input{});
        }
        if (stage.state() == decoder_state::finished) {
            continue;
        }
        if (index > 0 && wire_received_input && !stage.received_input()) {
            impl_->failure_ = http_content_decode_error::invalid_content;
            return http_transfer_coding_decode_result(0, http_transfer_coding_decode_failure(*impl_->failure_));
        }
        const auto finished = stage.finish_input();
        if (const auto* protocol_failure = finished.get_if<http_transfer_coding_decode_failure>()) {
            impl_->failure_ = protocol_failure->error();
            return http_transfer_coding_decode_result(0, http_transfer_coding_decode_failure(*impl_->failure_));
        }
    }
    return http_transfer_coding_decode_result(0, decode_complete{});
}

}  // namespace ruvia
