#pragma once

#include <array>
#include <cstddef>
#include <string_view>

#include "ruvia/byte_view.h"

namespace ruvia {

// Observation budget of the HTTP/2 and HTTP/3 fingerprint collectors: a
// collector fails once it has seen more frames, or more frame and field
// bytes, before the first request header block completes.
struct http_fingerprint_options final {
    std::size_t max_frames_{32};
    std::size_t max_bytes_{16384};
};

namespace detail {

template <std::size_t capacity_value>
class bounded_fingerprint_text final {
public:
    constexpr void clear() noexcept {
        size_ = 0;
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] constexpr bool push_back(char ch) noexcept {
        if (size_ >= capacity_value) {
            return false;
        }
        data_[size_++] = ch;
        return true;
    }
    [[nodiscard]] constexpr bool append(std::string_view text) noexcept {
        if (text.size() > capacity_value - size_) {
            return false;
        }
        for (const char ch : text) {
            data_[size_++] = ch;
        }
        return true;
    }
    [[nodiscard]] constexpr std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {data_.data(), size_};
    }
    std::string_view view() const&& = delete;

private:
    std::array<char, capacity_value> data_{};
    std::size_t size_{0};
};

}  // namespace detail

}  // namespace ruvia
