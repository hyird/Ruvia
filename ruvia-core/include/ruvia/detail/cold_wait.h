#pragma once

#include <cstdint>
#include <exception>
#include <stdexcept>
#include <utility>

namespace ruvia::detail {

// Worker-local. A failed start spends the attempt, but only publishing a
// continuation obliges the owner to keep the awaiter alive until resume().
class cold_wait final {
public:
    cold_wait() noexcept = default;
    cold_wait(const cold_wait&) = delete;
    cold_wait& operator=(const cold_wait&) = delete;
    cold_wait(cold_wait&& other) noexcept {
        if (std::exchange(other.phase_, phase::spent) != phase::cold) {
            std::terminate();
        }
    }
    cold_wait& operator=(cold_wait&&) = delete;
    ~cold_wait() {
        if (phase_ == phase::suspended) {
            std::terminate();
        }
    }

    void start() {
        if (phase_ != phase::cold) {
            throw std::logic_error("wait operation already started or moved from");
        }
        phase_ = phase::started;
    }

    void suspend() noexcept {
        if (phase_ != phase::started) {
            std::terminate();
        }
        phase_ = phase::suspended;
    }

    void resume() noexcept {
        if (phase_ != phase::started && phase_ != phase::suspended) {
            std::terminate();
        }
        phase_ = phase::spent;
    }

private:
    enum class phase : std::uint8_t { cold,
        started,
        suspended,
        spent };
    phase phase_{phase::cold};
};

}  // namespace ruvia::detail
