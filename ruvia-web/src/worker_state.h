#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "ruvia/worker_services.h"

namespace ruvia::detail {

// Factories run on the owning worker before dispatch. A failed factory
// unwinds the instances already created, on that same worker.
// Registration order remains the lifetime order (destruction is reversed),
// while a separate immutable type index gives request-time lookup one
// allocation-free binary search.
class worker_state_registry final {
public:
    explicit worker_state_registry(std::span<const worker_state_definition> definitions) {
        entries_.reserve(definitions.size());
        type_index_.reserve(definitions.size());
        try {
            for (const auto& definition : definitions) {
                instance_owner instance(definition.create_instance_(definition.factory_), definition.destroy_instance_);
                type_index_.push_back({definition.type_key_, instance.get()});
                entries_.push_back(std::move(instance));
            }
            std::ranges::sort(type_index_, std::less<const void*>{}, &type_index_entry_type::type_key_);
        } catch (...) {
            destroy_entries();
            throw;
        }
    }

    worker_state_registry(const worker_state_registry&) = delete;
    worker_state_registry& operator=(const worker_state_registry&) = delete;
    worker_state_registry(worker_state_registry&&) = delete;
    worker_state_registry& operator=(worker_state_registry&&) = delete;

    ~worker_state_registry() {
        destroy_entries();
    }

    [[nodiscard]] void* instance(const void* type_key) const noexcept {
        const auto match = std::ranges::lower_bound(type_index_, type_key, std::less<const void*>{}, &type_index_entry_type::type_key_);
        if (match == type_index_.end() || match->type_key_ != type_key) {
            return nullptr;
        }
        return match->instance_;
    }

private:
    // Borrowed definitions supply a no-op deleter.
    using instance_owner = std::unique_ptr<void, worker_state_definition::destroy_instance_type>;

    struct type_index_entry_type final {
        const void* type_key_{nullptr};
        void* instance_{nullptr};
    };

    void destroy_entries() noexcept {
        type_index_.clear();
        while (!entries_.empty()) {
            entries_.pop_back();
        }
    }

    std::vector<instance_owner> entries_;
    std::vector<type_index_entry_type> type_index_;
};

}  // namespace ruvia::detail
