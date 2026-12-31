#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

// A decoded HPACK or QPACK field section, before HTTP validation.
enum class http_field_observation_phase : std::uint8_t {
    begin,
    field,
    end,
};

enum class http_field_section : std::uint8_t {
    header,
    trailer,
};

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

// The format-specific prefix grows directly in the final output. The rest
// of the text is appended only when the first request section completes.
template <std::size_t capacity>
class fingerprint_capture {
public:
    [[nodiscard]] constexpr bool complete() const noexcept {
        return phase_ == phase::complete;
    }
    [[nodiscard]] constexpr bool failed() const noexcept {
        return phase_ == phase::failed;
    }
    [[nodiscard]] std::string_view fingerprint() const& noexcept RUVIA_LIFETIMEBOUND {
        return complete() ? fingerprint_.view() : std::string_view{};
    }
    std::string_view fingerprint() const&& = delete;
    [[nodiscard]] std::string take_fingerprint() && {
        std::string result(fingerprint());
        if (complete()) {
            fingerprint_.clear();
        }
        return result;
    }

protected:
    explicit fingerprint_capture(http_fingerprint_options options) noexcept;
    fingerprint_capture(const fingerprint_capture&) = default;
    fingerprint_capture& operator=(const fingerprint_capture&) = default;
    ~fingerprint_capture() = default;

    void reset_capture() noexcept;
    [[nodiscard]] bool charge_frame(std::uint64_t payload, std::size_t framing) noexcept;
    [[nodiscard]] bool append_prefix(std::uint64_t id, std::uint64_t value) noexcept;
    template <typename field_type>
    [[nodiscard]] bool finish_section(const field_type& field, bool valid_stream, std::string_view protocol_token) noexcept;
    void finish(bool success) noexcept {
        phase_ = success ? phase::complete : phase::failed;
    }

    bounded_fingerprint_text<capacity> fingerprint_{};
    bounded_fingerprint_text<128> pseudo_headers_{};
    std::optional<http_stream_id> first_stream_{};

private:
    enum class phase : std::uint8_t { collecting,
        complete,
        failed };
    http_fingerprint_options limits_;
    http_fingerprint_options remaining_;
    bool saw_regular_header_{false};
    phase phase_{phase::collecting};
};

}  // namespace detail

}  // namespace ruvia
