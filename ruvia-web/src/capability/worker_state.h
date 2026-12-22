#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/worker_services.h"

namespace ruvia::detail {

// Controllers and worker states can depend on earlier registrations. Detach
// each slot before running user code, including on partial construction.
inline void retire_worker_instances(std::vector<worker_instance>& instances) noexcept {
    while (!instances.empty()) {
        auto retiring = std::move(instances.back());
        instances.pop_back();
    }
}

// Factories run on the owning worker before dispatch. A failed factory
// unwinds the instances already created, on that same worker.
// Registration order remains the lifetime order (destruction is reversed),
// while a separate immutable type index gives request-time lookup one
// allocation-free binary search.
class worker_state_registry final {
public:
    explicit worker_state_registry(std::span<const worker_state_definition> definitions, const worker_state_registry* parent = nullptr) :
        worker_state_registry() {
        parent_ = parent;
        type_index_.reserve(definitions.size());
        for (const auto& definition : definitions) {
            if (const auto* borrowed = std::get_if<void*>(&definition.source_)) {
                type_index_.push_back({definition.type_key_, *borrowed});
                continue;
            }
            if (entries_.empty()) {
                entries_.reserve(definitions.size() - type_index_.size());
            }
            const auto& recipe = std::get<worker_state_definition::recipe>(definition.source_);
            auto instance = recipe.create_(recipe.factory_.get());
            entries_.push_back(std::move(instance.owner_));
            type_index_.push_back({definition.type_key_, instance.value_});
        }
        std::ranges::sort(type_index_, std::less<const void*>{}, &type_index_entry_type::type_key_);
    }

    worker_state_registry(const worker_state_registry&) = delete;
    worker_state_registry& operator=(const worker_state_registry&) = delete;
    worker_state_registry(worker_state_registry&&) = delete;
    worker_state_registry& operator=(worker_state_registry&&) = delete;

    ~worker_state_registry() {
        type_index_.clear();
        retire_worker_instances(entries_);
    }

    void set_parent(const worker_state_registry* parent) noexcept {
        parent_ = parent;
    }

    [[nodiscard]] const worker_state_registry* parent() const noexcept {
        return parent_;
    }

    [[nodiscard]] void* instance(const void* type_key) const noexcept {
        for (const auto* current = this; current != nullptr; current = current->parent_) {
            const auto match = std::ranges::lower_bound(current->type_index_, type_key, std::less<const void*>{}, &type_index_entry_type::type_key_);
            if (match != current->type_index_.end() && match->type_key_ == type_key) {
                return match->instance_;
            }
        }
        return nullptr;
    }

private:
    // Delegation makes the destructor responsible for factory failures too.
    worker_state_registry() = default;

    struct type_index_entry_type final {
        const void* type_key_{nullptr};
        void* instance_{nullptr};
    };

    std::vector<worker_instance> entries_;
    std::vector<type_index_entry_type> type_index_;
    const worker_state_registry* parent_{nullptr};
};

}  // namespace ruvia::detail
