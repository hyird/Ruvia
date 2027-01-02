#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "ruvia/utf8.h"

namespace ruvia::detail {

// RFC 6455 §§5.5.1, 5.6: a frame or read may split a scalar. Retain only
// a legal, incomplete suffix; callers check it against their remaining budget.
class websocket_utf8_fragments final {
public:
    [[nodiscard]] bool append(std::string_view fragment) noexcept {
        if (pending_size_ != 0) {
            const auto count = (std::min)(missing_bytes(), fragment.size());
            if (count == 0) {
                return true;
            }
            fragment.copy(pending_.data() + pending_size_, count);
            pending_size_ += static_cast<std::uint8_t>(count);
            const auto sequence = scan_utf8_sequence({pending_.data(), pending_size_}, 0);
            if (!sequence.well_formed_) {
                return sequence.length_ == pending_size_;
            }
            pending_size_ = 0;
            fragment.remove_prefix(count);
        }
        fragment.remove_prefix(utf8_prefix(fragment, fragment.size()).size());
        if (fragment.empty()) {
            return true;
        }
        const auto lead = static_cast<unsigned char>(fragment.front());
        if (lead < 0xC2 || lead > 0xF4 || scan_utf8_sequence(fragment, 0).length_ != fragment.size()) {
            return false;
        }
        pending_size_ = static_cast<std::uint8_t>(fragment.copy(pending_.data(), fragment.size()));
        return true;
    }

    [[nodiscard]] std::size_t missing_bytes() const noexcept {
        if (pending_size_ == 0) {
            return 0;
        }
        const auto lead = static_cast<unsigned char>(pending_[0]);
        return (lead >= 0xF0 ? 4U : (lead >= 0xE0 ? 3U : 2U)) - pending_size_;
    }

private:
    std::array<char, 4> pending_{};
    std::uint8_t pending_size_{0};
};

}  // namespace ruvia::detail
