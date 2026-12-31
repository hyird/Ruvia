#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia::detail {

// Worker-local pool of RFC 7692 permessage-deflate encoders and decoder for
// no-context-takeover directions. Not thread-safe; address is stable for
// borrowing connections on the same worker.
class websocket_deflate_codecs final {
public:
    websocket_deflate_codecs() noexcept = default;
    ~websocket_deflate_codecs() = default;
    websocket_deflate_codecs(const websocket_deflate_codecs&) = delete;
    websocket_deflate_codecs& operator=(const websocket_deflate_codecs&) = delete;
    websocket_deflate_codecs(websocket_deflate_codecs&&) = delete;
    websocket_deflate_codecs& operator=(websocket_deflate_codecs&&) = delete;

    [[nodiscard]] websocket_deflate_codec_provider provider() & noexcept RUVIA_LIFETIMEBOUND {
        return {
            .acquire_encoder_ = &acquire_encoder,
            .release_encoder_ = &release_encoder,
            .acquire_decoder_ = &acquire_decoder,
            .release_decoder_ = &release_decoder,
            .context_ = this,
        };
    }
    websocket_deflate_codec_provider provider() && = delete;

private:
    static constexpr int min_window_bits = 8;
    static constexpr int max_window_bits = 15;
    static constexpr int compression_levels = 10;
    static constexpr int pooled_mem_level = 8;
    static constexpr std::size_t slot_count = static_cast<std::size_t>((max_window_bits - min_window_bits + 1) * compression_levels);

    struct slots_type final {
        std::array<std::unique_ptr<websocket_deflate_encoder>, slot_count> encoders_{};
        std::unique_ptr<websocket_deflate_decoder> decoder_;
    };

    [[nodiscard]] static bool poolable_encoder(websocket_deflate_message_options options) noexcept {
        return options.window_bits_ >= min_window_bits && options.window_bits_ <= max_window_bits && options.compression_level_ >= 0 && options.compression_level_ < compression_levels && options.mem_level_ == pooled_mem_level;
    }

    [[nodiscard]] static std::size_t encoder_index(websocket_deflate_message_options options) noexcept {
        return static_cast<std::size_t>((options.window_bits_ - min_window_bits) * compression_levels + options.compression_level_);
    }

    static std::unique_ptr<websocket_deflate_encoder> acquire_encoder(void* context, websocket_deflate_message_options options) noexcept {
        auto& self = *static_cast<websocket_deflate_codecs*>(context);
        if (!self.slots_ || !poolable_encoder(options)) {
            return nullptr;
        }
        return std::move(self.slots_->encoders_[encoder_index(options)]);
    }

    static void release_encoder(void* context, std::unique_ptr<websocket_deflate_encoder> encoder) noexcept {
        if (!encoder) {
            return;
        }
        const auto options = encoder->options();
        if (!poolable_encoder(options)) {
            return;
        }
        auto& self = *static_cast<websocket_deflate_codecs*>(context);
        if (!self.slots_) {
            try {
                self.slots_ = std::make_unique<slots_type>();
            } catch (...) {
                return;
            }
        }
        auto& slot = self.slots_->encoders_[encoder_index(options)];
        if (!slot) {
            slot = std::move(encoder);
        }
    }

    static std::unique_ptr<websocket_deflate_decoder> acquire_decoder(void* context) noexcept {
        auto& self = *static_cast<websocket_deflate_codecs*>(context);
        return self.slots_ ? std::move(self.slots_->decoder_) : nullptr;
    }

    static void release_decoder(void* context, std::unique_ptr<websocket_deflate_decoder> decoder) noexcept {
        if (!decoder) {
            return;
        }
        auto& self = *static_cast<websocket_deflate_codecs*>(context);
        if (!self.slots_) {
            try {
                self.slots_ = std::make_unique<slots_type>();
            } catch (...) {
                return;
            }
        }
        if (!self.slots_->decoder_) {
            self.slots_->decoder_ = std::move(decoder);
        }
    }

    std::unique_ptr<slots_type> slots_;
};

}  // namespace ruvia::detail
