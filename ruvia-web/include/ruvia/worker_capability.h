#pragma once

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class event_loop_ref;

inline constexpr std::string_view default_capability_alias = "default";

inline void validate_capability_alias(std::string_view alias, const char* empty_message) {
    if (alias.empty()) {
        throw std::invalid_argument(empty_message);
    }
}

// Every named worker capability has the same startup representation: an alias
// plus validated, normalized configuration storage.
template <typename storage_type>
struct named_capability_definition final {
    using config_storage_type = storage_type;

    std::string alias_;
    storage_type config_;
};

// Replaces the definition registered under replacement.alias_ in place, so
// existing aliases preserve registration order, or appends a new alias.
template <typename definition_type>
    requires std::is_nothrow_move_constructible_v<definition_type>
void upsert_named_capability_definition(std::vector<definition_type>& definitions, definition_type&& replacement, std::optional<definition_type>& retired) {
    const std::string_view alias = replacement.alias_;
    for (auto& definition : definitions) {
        if (std::string_view(definition.alias_) == alias) {
            if (std::addressof(definition) == std::addressof(replacement)) {
                return;
            }
            retired.emplace(std::move(definition));
            std::destroy_at(&definition);
            std::construct_at(&definition, std::move(replacement));
            return;
        }
    }
    definitions.push_back(std::move(replacement));
}

// Validates the complete startup alias set without allocating. Capability
// owners call this before constructing pools, so an invalid later definition
// cannot leave a partially built worker capability graph behind.
template <typename entries_type>
void validate_capability_aliases(const entries_type& entries, const char* empty_message, const char* duplicate_message) {
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const std::string_view alias = entries[index].alias_;
        validate_capability_alias(alias, empty_message);
        for (std::size_t previous = 0; previous < index; ++previous) {
            if (std::string_view(entries[previous].alias_) == alias) {
                throw std::invalid_argument(duplicate_message);
            }
        }
    }
}

// Immutable startup-built index shared by worker-local named capabilities.
// It owns one copy of each alias and binds it to the source registration
// position; source definitions need not outlive build(). Request-time lookup
// performs one allocation-free binary search.
class named_capability_index final {
public:
    named_capability_index() = default;
    void build(std::initializer_list<std::string_view> aliases) {
        build_aliases(aliases, [](std::string_view alias) noexcept {
            return alias;
        });
    }

    template <typename entries_type>
    void build(const entries_type& entries) {
        build_aliases(entries, [](const auto& entry_value) noexcept -> std::string_view {
            return entry_value.alias_;
        });
    }

    [[nodiscard]] std::optional<std::size_t> find(std::string_view alias) const noexcept {
        const auto match = std::ranges::lower_bound(aliases_, alias, {}, &named_capability_index::alias_view);
        if (match == aliases_.end() || match->alias_ != alias) {
            return std::nullopt;
        }
        return match->index_;
    }

    [[nodiscard]] std::optional<std::size_t> default_index() const noexcept {
        return default_index_;
    }

private:
    struct indexed_alias_type final {
        std::string alias_;
        std::size_t index_;
    };

    [[nodiscard]] static std::string_view alias_view(const indexed_alias_type& entry_value) noexcept {
        return entry_value.alias_;
    }

    template <typename entries_type, typename alias_projection_type>
    void build_aliases(const entries_type& entries, alias_projection_type alias_projection) {
        std::vector<indexed_alias_type> aliases;
        aliases.reserve(entries.size());
        std::optional<std::size_t> default_index;
        std::size_t index = 0;
        for (const auto& entry : entries) {
            const std::string_view alias = alias_projection(entry);
            aliases.push_back(indexed_alias_type{std::string(alias), index});
            if (alias == default_capability_alias) {
                default_index = index;
            }
            ++index;
        }
        std::ranges::sort(aliases, {}, &named_capability_index::alias_view);
        aliases_.swap(aliases);
        default_index_ = default_index;
    }

    std::vector<indexed_alias_type> aliases_;
    std::optional<std::size_t> default_index_;
};

// Type-erased lifecycle operations for an optional worker-local capability
// registry (such as SQL databases or Redis from ruvia-db, or custom downstream
// worker services). Capabilities are started in ascending start_order_ and
// joined/destroyed in reverse order. On normal shutdown a peer provider is
// closed only after its dependants have joined; startup interruption closes
// every capability immediately.
struct erased_capability_ops final {
    void (*destroy_)(void*) noexcept {nullptr};
    bool (*empty_)(const void*) noexcept {nullptr};
    task<void> (*connect_)(void*){nullptr};
    void (*close_now_)(void*) noexcept {nullptr};
    task<void> (*join_)(void*){nullptr};
};

class erased_capability_registry final {
public:
    constexpr erased_capability_registry() noexcept = default;
    erased_capability_registry(void* instance, const erased_capability_ops* ops) noexcept :
        instance_(instance),
        ops_(ops) {}
    ~erased_capability_registry() {
        reset();
    }

    erased_capability_registry(const erased_capability_registry&) = delete;
    erased_capability_registry& operator=(const erased_capability_registry&) = delete;
    erased_capability_registry(erased_capability_registry&& other) noexcept :
        instance_(std::exchange(other.instance_, nullptr)),
        ops_(std::exchange(other.ops_, nullptr)) {}
    erased_capability_registry& operator=(erased_capability_registry&& other) noexcept {
        if (this != &other) {
            reset();
            instance_ = std::exchange(other.instance_, nullptr);
            ops_ = std::exchange(other.ops_, nullptr);
        }
        return *this;
    }

    void reset() noexcept {
        auto* const instance = std::exchange(instance_, nullptr);
        const auto* const ops = std::exchange(ops_, nullptr);
        if (instance != nullptr && ops != nullptr && ops->destroy_ != nullptr) {
            ops->destroy_(instance);
        }
    }

    [[nodiscard]] void* raw() const noexcept {
        return instance_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return instance_ == nullptr || ops_ == nullptr || ops_->empty_ == nullptr || ops_->empty_(instance_);
    }

    [[nodiscard]] task<void> connect() {
        return ops_->connect_(instance_);
    }

    void close_now() noexcept {
        if (instance_ != nullptr && ops_ != nullptr && ops_->close_now_ != nullptr) {
            ops_->close_now_(instance_);
        }
    }

    [[nodiscard]] bool has_join() const noexcept {
        return instance_ != nullptr && ops_ != nullptr && ops_->join_ != nullptr;
    }

    [[nodiscard]] task<void> join() {
        return ops_->join_(instance_);
    }

private:
    void* instance_{nullptr};
    const erased_capability_ops* ops_{nullptr};
};

struct worker_capability_extension final {
    // Only valid during create_. A successful lookup by an installed
    // extension borrows an earlier provider through the extension's join.
    using peer_lookup_type = void* (*)(void* lookup_context, const void* key) noexcept;
    using create_type = void* (*)(const event_loop_ref& loop, const void* app_config, peer_lookup_type lookup_peer, void* lookup_context);

    const void* key_{nullptr};
    int start_order_{0};
    std::shared_ptr<void> app_config_{};
    create_type create_{nullptr};
    erased_capability_ops ops_{};
};

// Upserts `replacement` into an immutable copy-on-write snapshot of the
// definitions under `extension.key_`, adding `extension` on first registration.
// All `definition_type` copies, allocations, and destructions occur outside
// the host's configuration lock.
template <typename definition_type, typename host_type>
host_type& register_capability_definition(host_type& host, worker_capability_extension extension, definition_type replacement, const char* running_message) {
    host.require_stopped(running_message);
    const std::string_view replacement_alias(replacement.alias_);
    bool committed = false;
    while (!committed) {
        std::shared_ptr<void> current_snapshot;
        std::size_t needed_extensions = 0;
        host.edit_capability_extension(
            [&](std::vector<worker_capability_extension>& extensions) {
            if (const auto existing = std::ranges::find(extensions, extension.key_, &worker_capability_extension::key_); existing != extensions.end()) {
                current_snapshot = existing->app_config_;
            } else if (extensions.size() == extensions.capacity()) {
                needed_extensions = (std::max)(extensions.capacity() * 2U, std::size_t{4});
            }
        },
            running_message);
        if (needed_extensions != 0) {
            std::vector<worker_capability_extension> grown_extensions;
            grown_extensions.reserve(needed_extensions);
            std::vector<worker_capability_extension> retired_extensions;
            host.edit_capability_extension(
                [&](std::vector<worker_capability_extension>& extensions) {
                if (extensions.capacity() < grown_extensions.capacity()) {
                    for (auto& current : extensions) {
                        grown_extensions.push_back(std::move(current));
                    }
                    retired_extensions.swap(extensions);
                    extensions.swap(grown_extensions);
                }
            },
                running_message);
            continue;
        }
        auto next_definitions = std::make_shared<std::vector<definition_type>>();
        if (current_snapshot != nullptr) {
            const auto& current = *static_cast<const std::vector<definition_type>*>(current_snapshot.get());
            next_definitions->reserve(current.size() + 1U);
            bool replaced = false;
            for (const auto& item : current) {
                if (!replaced && std::string_view(item.alias_) == replacement_alias) {
                    next_definitions->emplace_back(replacement);
                    replaced = true;
                } else {
                    next_definitions->emplace_back(item);
                }
            }
            if (!replaced) {
                next_definitions->emplace_back(replacement);
            }
        } else {
            next_definitions->reserve(1U);
            next_definitions->emplace_back(replacement);
        }
        std::shared_ptr<void> retired_snapshot;
        host.edit_capability_extension(
            [&](std::vector<worker_capability_extension>& extensions) {
            const auto existing = std::ranges::find(extensions, extension.key_, &worker_capability_extension::key_);
            if (existing == extensions.end()) {
                if (current_snapshot != nullptr || extensions.size() == extensions.capacity()) {
                    return;
                }
                extension.app_config_ = std::move(next_definitions);
                extensions.push_back(std::move(extension));
                committed = true;
                return;
            }
            if (existing->app_config_ != current_snapshot) {
                return;
            }
            retired_snapshot = std::exchange(existing->app_config_, std::move(next_definitions));
            committed = true;
        },
            running_message);
    }
    return host;
}

// Removes the extension under `key`; its definitions and retired vector storage
// are destroyed after the host releases its configuration lock.
template <typename host_type>
host_type& clear_capability_extension(host_type& host, const void* key, const char* running_message) {
    for (;;) {
        std::size_t current_size = 0;
        bool found = false;
        host.edit_capability_extension(
            [&](std::vector<worker_capability_extension>& extensions) {
            const auto existing = std::ranges::find(extensions, key, &worker_capability_extension::key_);
            if (existing != extensions.end()) {
                found = true;
                current_size = extensions.size();
            }
        },
            running_message);
        if (!found) {
            return host;
        }
        std::vector<worker_capability_extension> replacement;
        replacement.reserve(current_size);
        std::vector<worker_capability_extension> retired;
        bool committed = false;
        host.edit_capability_extension(
            [&](std::vector<worker_capability_extension>& extensions) {
            const auto existing = std::ranges::find(extensions, key, &worker_capability_extension::key_);
            if (existing == extensions.end()) {
                committed = true;
                return;
            }
            if (extensions.size() - 1U > replacement.capacity()) {
                return;
            }
            for (auto& current : extensions) {
                if (current.key_ != key) {
                    replacement.push_back(std::move(current));
                }
            }
            retired.swap(extensions);
            extensions.swap(replacement);
            committed = true;
        },
            running_message);
        if (committed) {
            return host;
        }
    }
}

}  // namespace ruvia
