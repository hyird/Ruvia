#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
#include <atomic>
#include <memory>
#endif

#include "ruvia/response_send.h"

namespace ruvia::detail {

// Confined to the request worker. No owner or application callback crosses a
// protocol/transport completion boundary. Unobserved buffered sends stay idle.
class response_send_tracker final {
    using clock = std::chrono::steady_clock;

    [[nodiscard]] static std::uint64_t micros(clock::duration elapsed) noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    }

    struct phase final {
        clock::duration total_{};
        std::optional<clock::time_point> start_;

        [[nodiscard]] clock::duration elapsed() const noexcept {
            return start_ ? total_ + (clock::now() - *start_) : total_;
        }
    };

public:
    class interval final {
    public:
        explicit interval(phase* value) noexcept :
            phase_(value) {
            if (phase_) {
                phase_->start_ = clock::now();
            }
        }
        interval(const interval&) = delete;
        interval& operator=(const interval&) = delete;
        interval(interval&& other) noexcept :
            phase_(std::exchange(other.phase_, nullptr)) {}
        ~interval() {
            if (phase_) {
                phase_->total_ = phase_->elapsed();
                phase_->start_.reset();
            }
        }

    private:
        phase* phase_;
    };

#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
    // The Windows UDP acceptor is the sole writer. Publish the first timestamp
    // with the first non-zero count, without pointing back into a request frame.
    struct datagram_progress final {
        void written(std::size_t count) noexcept {
            if (count != 0) {
                const auto previous = bytes_.load(std::memory_order_relaxed);
                if (previous == 0) {
                    first_ = clock::now();
                }
                bytes_.store(previous + count, std::memory_order_release);
            }
        }

        std::atomic<std::uint64_t> bytes_{};
        clock::time_point first_{};
    };

    void observe_datagrams(std::shared_ptr<const datagram_progress> progress) noexcept {
        datagrams_ = std::move(progress);
    }
#endif

    void begin() noexcept {
#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
        datagrams_.reset();
#endif
        progress_ = {};
        progress_.state_ = response_send_state::preparing;
        started_ = clock::now();
        file_io_ = {};
        backpressure_ = {};
    }

    void sending(std::optional<std::uint64_t> expected = {}) noexcept {
        if (progress_.state_ == response_send_state::preparing) {
            progress_.state_ = response_send_state::sending;
            progress_.expected_body_bytes_ = expected;
            progress_.prepare_micros_ = micros(clock::now() - started_);
        }
    }

    void written(std::size_t bytes) noexcept {
        if (bytes != 0 && progress_.state_ == response_send_state::sending) {
            if (progress_.body_bytes_ == 0) {
                progress_.first_body_micros_ = micros(clock::now() - started_);
            }
            progress_.body_bytes_ += bytes;
        }
    }

    [[nodiscard]] interval file_io(bool reading = true) noexcept {
        return interval(reading && active() ? &file_io_ : nullptr);
    }
    [[nodiscard]] interval backpressure() noexcept {
        return interval(active() ? &backpressure_ : nullptr);
    }

    [[nodiscard]] response_send_progress snapshot() const noexcept {
        auto result = progress_;
#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
        if (datagrams_) {
            result.body_bytes_ = datagrams_->bytes_.load(std::memory_order_acquire);
            if (result.body_bytes_ != 0) {
                result.first_body_micros_ = micros(datagrams_->first_ - started_);
            }
        }
#endif
        if (result.state_ == response_send_state::preparing) {
            result.prepare_micros_ = micros(clock::now() - started_);
        } else if (result.state_ == response_send_state::sending) {
            result.send_micros_ = micros(clock::now() - started_) - result.prepare_micros_;
        }
        result.file_io_micros_ = micros(file_io_.elapsed());
        result.backpressure_micros_ = micros(backpressure_.elapsed());
        return result;
    }

    void finish(bool success) noexcept {
        if (active()) {
            progress_ = snapshot();
            progress_.state_ = success ? response_send_state::completed : response_send_state::failed;
        }
    }

private:
    [[nodiscard]] bool active() const noexcept {
        return progress_.state_ == response_send_state::preparing || progress_.state_ == response_send_state::sending;
    }

#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
    std::shared_ptr<const datagram_progress> datagrams_;
#endif
    response_send_progress progress_;
    clock::time_point started_{};
    phase file_io_;
    phase backpressure_;
};

}  // namespace ruvia::detail
