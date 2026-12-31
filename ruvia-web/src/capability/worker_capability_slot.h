#pragma once

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "ruvia/worker_capability.h"

namespace ruvia::detail {

// The snapshot pins factories and registration addresses. The schedule is
// in lifetime order; provider arguments are slices in declaration order.
struct compiled_worker_capabilities final {
    struct step final {
        const worker_capability_entry* entry_;
        std::size_t provider_offset_;
        bool retained_;
    };
    struct lookup final {
        const void* key_;
        std::size_t slot_;
    };

    [[nodiscard]] std::optional<std::size_t> find(const void* key) const noexcept;

    worker_capability_snapshot snapshot_;
    std::vector<step> order_;
    std::vector<std::size_t> providers_;
    std::vector<lookup> index_;
};

struct worker_capability_slot final {
    const worker_capability_entry& entry_;
    worker_instance registry_;
    bool retained_;
    bool closed_{};

    void close() noexcept {
        if (!std::exchange(closed_, true)) {
            entry_.close_now_(registry_.get());
        }
    }
};

}  // namespace ruvia::detail
