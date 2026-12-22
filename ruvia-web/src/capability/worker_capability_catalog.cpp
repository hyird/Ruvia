#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/worker_capability.h"

namespace ruvia {

void validate_capability_alias(std::string_view alias, const char* empty_message) {
    if (alias.empty()) {
        throw std::invalid_argument(empty_message);
    }
}

void named_capability_index::build(std::initializer_list<std::string_view> aliases) {
    build_aliases(aliases, [](std::string_view alias) noexcept {
        return alias;
    });
}

std::optional<std::size_t> named_capability_index::find(std::string_view alias) const noexcept {
    const auto match = std::ranges::lower_bound(aliases_, alias, {}, &named_capability_index::alias_view);
    if (match == aliases_.end() || match->alias_ != alias) {
        return std::nullopt;
    }
    return match->index_;
}

bool worker_capability_catalog::try_swap(const worker_capability_catalog& expected, worker_capability_catalog& replacement) noexcept {
    if (entries_ != expected.entries_) {
        return false;
    }
    entries_.swap(replacement.entries_);
    return true;
}

const detail::worker_capability_entry* worker_capability_catalog::find(const void* key) const noexcept {
    if (!entries_) {
        return nullptr;
    }
    const auto it = std::ranges::find(*entries_, key, &detail::worker_capability_entry::key_);
    return it == entries_->end() ? nullptr : std::addressof(*it);
}

void worker_capability_catalog::replace(detail::worker_capability_entry entry) {
    const auto* existing = find(entry.key_);
    auto next = std::make_shared<std::vector<detail::worker_capability_entry>>();
    next->reserve((entries_ ? entries_->size() : 0U) + (existing ? 0U : 1U));
    if (entries_) {
        for (const auto& current : *entries_) {
            if (std::addressof(current) == existing) {
                next->push_back(std::move(entry));
            } else {
                next->push_back(current);
            }
        }
    }
    if (!existing) {
        next->push_back(std::move(entry));
    }
    entries_ = std::move(next);
}

void worker_capability_catalog::remove(const void* key) {
    if (!find(key)) {
        return;
    }
    if (entries_->size() == 1U) {
        entries_.reset();
        return;
    }
    auto next = std::make_shared<std::vector<detail::worker_capability_entry>>();
    next->reserve(entries_->size() - 1U);
    for (const auto& current : *entries_) {
        if (current.key_ != key) {
            next->push_back(current);
        }
    }
    entries_ = std::move(next);
}

worker_capability_plan worker_capability_catalog::compile() const {
    worker_capability_plan plan;
    if (!entries_ || std::ranges::none_of(*entries_, [](const auto& entry) {
        return !entry.dependencies_.empty();
    })) {
        plan.entries_ = entries_;
        return plan;
    }
    // Select the first ready registration each time. No factory can run
    // until the entire graph, including disconnected components, is valid.
    const auto& entries = *entries_;
    std::vector<std::size_t> pending;
    pending.reserve(entries.size());
    for (const auto& entry : entries) {
        for (const auto* dependency : entry.dependencies_) {
            if (!find(dependency)) {
                throw std::invalid_argument("missing worker capability dependency");
            }
        }
        pending.push_back(entry.dependencies_.size());
    }
    auto ordered = std::make_shared<std::vector<detail::worker_capability_entry>>();
    ordered->reserve(entries.size());
    while (ordered->size() != entries.size()) {
        const auto ready = std::ranges::find(pending, 0U);
        if (ready == pending.end()) {
            throw std::invalid_argument("cyclic worker capability dependencies");
        }
        ordered->push_back(entries[static_cast<std::size_t>(ready - pending.begin())]);
        *ready = std::dynamic_extent;
        auto& provider = ordered->back();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            for (const auto* dependency : entries[i].dependencies_) {
                if (dependency == provider.key_) {
                    --pending[i];
                    provider.retained_ = true;
                }
            }
        }
    }
    plan.entries_ = std::move(ordered);
    return plan;
}

}  // namespace ruvia
