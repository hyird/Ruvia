#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "ruvia/decimal_text.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia::detail {

// The field parser has removed identity and bounded the nonempty stack. Each
// stage drains its output downstream before its input buffer can be reused.
class content_decode_pipeline final {
public:
    static constexpr std::size_t chunk_bytes = 16 * 1024;

    content_decode_pipeline(std::span<const http_content_coding> codings, http_content_decode_options options, std::size_t max_ratio = 0) :
        edges_(codings.size() > 1 ? std::make_unique<edge[]>(codings.size() - 1) : nullptr),
        edge_count_(codings.size() - 1),
        max_ratio_(max_ratio) {
        for (std::size_t i = 0; i <= edge_count_; ++i) {
            stage_at(i).decoder_.emplace(codings[edge_count_ - i], options);
        }
    }

    [[nodiscard]] bool has_pending_work() const noexcept {
        return draining_;
    }

    [[nodiscard]] bool ratio_exceeded() const noexcept {
        return ratio_exceeded_;
    }

    // Wire input stays with the caller. Only the final output borrows scratch
    // past this call. The reservation covers all live inter-stage capacities.
    template <typename reservation_type>
    [[nodiscard]] http_content_decode_result decode(std::string_view wire, std::span<char> scratch, std::size_t output_limit, reservation_type& reservation) {
        std::size_t consumed = 0;
        for (;;) {
            auto& current = stage_at(cursor_);
            auto* const previous = cursor_ == 0 ? nullptr : &edges_[cursor_ - 1].buffer_;
            auto* const next = cursor_ == edge_count_ ? nullptr : &edges_[cursor_].buffer_;
            const auto input = previous ? previous->view() : wire.substr(consumed);
            // Do not allocate an entire window for a short first chunk. Once
            // the edge has room, decode straight into its empty storage.
            const bool direct = next != nullptr && next->capacity() >= scratch.size();
            const auto target = next == nullptr ? scratch.first(output_limit) : direct ? next->prepare_spare().first(scratch.size())
                                                                                       : scratch;
            const auto step = current.decoder_->decode(input, target);
            const auto used = step.consumed_bytes();
            if (previous) {
                previous->consume(used);
            } else {
                consumed += used;
                wire_bytes_ = saturating_add(wire_bytes_, used);
            }
            if (const auto* output = step.get_if<decode_output>()) {
                const auto chunk = output->text();
                current.output_bytes_ += chunk.size();
                if (max_ratio_ != 0 && current.output_bytes_ > ratio_grace_bytes && exceeds_ratio(current.output_bytes_)) {
                    ratio_exceeded_ = true;
                    return {consumed, http_content_decode_failure(http_content_decode_error::decoded_size_exceeded)};
                }
                if (next == nullptr) {
                    draining_ = true;
                    return {consumed, *output};
                }
                if (direct) {
                    next->commit(chunk.size());
                } else {
                    if (next->capacity() < chunk.size()) {
                        // No unread bytes survive a refill. Retire old storage
                        // before reserving its replacement, also on tight budgets.
                        edge_bytes_ -= next->capacity();
                        next->clear_retaining_small(0);
                        // Small changes in fragment size must not force a new
                        // allocation on every refill. Never exceed one window.
                        const auto capacity = (std::min)(std::bit_ceil(chunk.size()), scratch.size());
                        edge_bytes_ += capacity;
                        reservation.resize_to(edge_bytes_);
                        next->reserve(capacity);
                    }
                    next->append(chunk);
                }
                ++cursor_;
                continue;
            }
            if (const auto* failure = step.get_if<http_content_decode_failure>()) {
                return {consumed, *failure};
            }
            // A finished decoder replays completion with zero consumption.
            // Later bytes from the transport or another layer are not padding.
            if (used != input.size()) {
                return {consumed, http_content_decode_failure(http_content_decode_error::invalid_content)};
            }
            if (cursor_ == 0) {
                draining_ = false;
                return {consumed, decode_need_input{}};
            }
            --cursor_;
        }
    }

    // Called only after draining to need_input and reaching framed EOF.
    [[nodiscard]] std::optional<http_content_decode_error> finish_input() noexcept {
        for (std::size_t i = 0; i <= edge_count_; ++i) {
            auto& current = stage_at(i);
            const auto end = current.decoder_->finish_input();
            if (const auto* failure = end.get_if<http_content_decode_failure>()) {
                return failure->error();
            }
            // Only an empty wire representation may omit any coding's frame.
            if (i != edge_count_ && wire_bytes_ != 0 && current.output_bytes_ == 0) {
                return http_content_decode_error::invalid_content;
            }
        }
        return std::nullopt;
    }

private:
    struct stage final {
        std::optional<http_content_decoder> decoder_;
        std::size_t output_bytes_{0};
    };

    struct edge final {
        http_io_buffer buffer_;
        stage downstream_;
    };

    [[nodiscard]] stage& stage_at(std::size_t index) noexcept {
        return index == 0 ? first_ : edges_[index - 1].downstream_;
    }

    static constexpr std::size_t ratio_grace_bytes = 1024 * 1024;

    [[nodiscard]] bool exceeds_ratio(std::size_t bytes) const noexcept {
        const auto denominator = (std::max)(std::size_t{1}, wire_bytes_);
        return denominator <= (std::numeric_limits<std::size_t>::max)() / max_ratio_ && bytes > denominator * max_ratio_;
    }

    // One coding needs neither a stage array nor an intermediate buffer.
    stage first_;
    std::unique_ptr<edge[]> edges_;
    std::size_t edge_count_;
    std::size_t max_ratio_;
    std::size_t wire_bytes_{0};
    std::size_t edge_bytes_{0};
    std::size_t cursor_{0};
    bool draining_{false};
    bool ratio_exceeded_{false};
};

}  // namespace ruvia::detail
