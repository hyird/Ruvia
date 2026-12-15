#pragma once

#include <memory>

#include "ruvia/worker_capability.h"

namespace ruvia::detail {

// SQL must join after its operation scopes retire; Redis joins its pools directly.
template <typename registry_type, auto join>
[[nodiscard]] constexpr erased_capability_ops backend_capability_ops() noexcept {
    erased_capability_ops ops;
    ops.destroy_ = [](void* instance) noexcept {
        std::default_delete<registry_type>{}(static_cast<registry_type*>(instance));
    };
    ops.empty_ = [](const void* instance) noexcept {
        return static_cast<const registry_type*>(instance)->empty();
    };
    ops.connect_ = [](void* instance) {
        return static_cast<registry_type*>(instance)->connect();
    };
    ops.close_now_ = [](void* instance) noexcept {
        static_cast<registry_type*>(instance)->close_now();
    };
    ops.join_ = [](void* instance) {
        return (static_cast<registry_type*>(instance)->*join)();
    };
    return ops;
}

}  // namespace ruvia::detail
