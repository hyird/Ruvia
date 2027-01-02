#include <algorithm>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capability/worker_capability_slot.h"
#include "ruvia/worker_capability.h"

namespace ruvia {

void validate_capability_alias(std::string_view alias, const char* empty_message) {
    if (alias.empty()) {
        throw std::invalid_argument(empty_message);
    }
}

named_capability_index::named_capability_index(std::initializer_list<std::string_view> aliases) {
    aliases_.reserve(aliases.size());
    for (const auto alias : aliases) {
        add(alias);
    }
    seal();
}

named_capability_index::named_capability_index(named_capability_index&& other) noexcept :
    aliases_(std::move(other.aliases_)),
    default_index_(std::exchange(other.default_index_, std::nullopt)) {}

named_capability_index& named_capability_index::operator=(const named_capability_index& other) {
    // An in-place string copy can fail after replacing a prefix of the
    // sorted table. Publish aliases and the cached default together.
    if (this != &other) {
        *this = named_capability_index(other);
    }
    return *this;
}

named_capability_index& named_capability_index::operator=(named_capability_index&& other) noexcept {
    if (this != &other) {
        aliases_ = std::move(other.aliases_);
        default_index_ = std::exchange(other.default_index_, std::nullopt);
    }
    return *this;
}

void named_capability_index::add(std::string_view alias) {
    validate_capability_alias(alias, "worker capability alias must not be empty");
    if (alias == default_capability_alias) {
        default_index_ = aliases_.size();
    }
    aliases_.push_back({std::string(alias), aliases_.size()});
}

void named_capability_index::seal() {
    std::ranges::sort(aliases_, {}, &indexed_alias_type::alias_);
    if (std::ranges::adjacent_find(aliases_, {}, &indexed_alias_type::alias_) != aliases_.end()) {
        throw std::invalid_argument("duplicate worker capability alias");
    }
}

std::optional<std::size_t> named_capability_index::find(std::string_view alias) const noexcept {
    if (alias == default_capability_alias) {
        return default_index_;
    }
    const auto match = std::ranges::lower_bound(aliases_, alias, {}, &indexed_alias_type::alias_);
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

std::optional<std::size_t> detail::compiled_worker_capabilities::find(const void* key) const noexcept {
    const auto match = std::ranges::lower_bound(index_, key, std::less<const void*>{}, &lookup::key_);
    if (match == index_.end() || match->key_ != key) {
        return std::nullopt;
    }
    return match->slot_;
}

namespace {

void order_dependencies(detail::compiled_worker_capabilities& program, std::size_t edges) {
    struct node final {
        std::size_t pending_;
        std::size_t offset_;
        std::size_t slot_;
        std::vector<std::size_t> consumers_;
    };
    const auto& entries = *program.snapshot_;
    std::vector<node> nodes(entries.size());
    // A min-heap preserves registration priority even when a newly ready
    // consumer precedes an independent registration already in the queue.
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
    program.providers_.reserve(edges);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        auto& current = nodes[i];
        current.offset_ = program.providers_.size();
        current.pending_ = entries[i].dependencies_.size();
        if (current.pending_ == 0) {
            ready.push(i);
        }
        for (const auto* key : entries[i].dependencies_) {
            const auto provider = program.find(key);
            if (!provider) {
                throw std::invalid_argument("missing worker capability dependency");
            }
            nodes[*provider].consumers_.push_back(i);
            program.providers_.push_back(*provider);
        }
    }
    while (!ready.empty()) {
        const auto i = ready.top();
        ready.pop();
        auto& current = nodes[i];
        current.slot_ = program.order_.size();
        program.order_.push_back({&entries[i], current.offset_, !current.consumers_.empty()});
        for (const auto consumer : current.consumers_) {
            if (--nodes[consumer].pending_ == 0) {
                ready.push(consumer);
            }
        }
    }
    if (program.order_.size() != entries.size()) {
        throw std::invalid_argument("cyclic worker capability dependencies");
    }
    // Both tables now refer to final slots, not registration positions.
    for (auto& provider : program.providers_) {
        provider = nodes[provider].slot_;
    }
    for (auto& lookup : program.index_) {
        lookup.slot_ = nodes[lookup.slot_].slot_;
    }
}

}  // namespace

worker_capability_plan worker_capability_catalog::compile() const {
    worker_capability_plan plan;
    if (!entries_) {
        return plan;
    }
    const auto source = *this;
    auto program = std::make_shared<detail::compiled_worker_capabilities>();
    program->snapshot_ = source.entries_;
    const auto& entries = *source.entries_;
    program->index_.reserve(entries.size());
    program->order_.reserve(entries.size());
    std::size_t edges = 0;
    for (const auto& entry : entries) {
        program->index_.push_back({entry.key_, program->index_.size()});
        edges += entry.dependencies_.size();
    }
    std::ranges::sort(program->index_, std::less<const void*>{}, &detail::compiled_worker_capabilities::lookup::key_);
    if (edges != 0) {
        order_dependencies(*program, edges);
    } else {
        for (const auto& entry : entries) {
            program->order_.push_back({&entry, 0, false});
        }
    }
    for (const auto& entry : entries) {
        if (entry.validate_) {
            entry.validate_(entry.factory_.get(), source);
        }
    }
    plan.program_ = std::move(program);
    return plan;
}

}  // namespace ruvia
