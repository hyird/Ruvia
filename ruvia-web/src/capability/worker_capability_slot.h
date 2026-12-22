#pragma once

#include <utility>

#include "ruvia/worker_capability.h"

namespace ruvia::detail {

struct worker_capability_slot final {
    const worker_capability_entry& entry_;
    worker_instance registry_;
    bool closed_{};

    void close() noexcept {
        if (!std::exchange(closed_, true)) {
            entry_.close_now_(registry_.get());
        }
    }
};

}  // namespace ruvia::detail
