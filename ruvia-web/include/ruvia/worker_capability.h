#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class router;
class test_app;
class worker_capability_catalog;

inline constexpr std::string_view default_capability_alias = "default";

void validate_capability_alias(std::string_view alias, const char* empty_message);

// Every named worker capability has the same startup representation: an alias
// plus validated, normalized configuration storage.
template <typename storage_type>
struct named_capability_definition final {
    using config_storage_type = storage_type;

    std::string alias_;
    storage_type config_;
};

// An independently owned, validated alias set. Registration order is also
// the index used by every worker; only the lookup table is sorted.
class named_capability_index final {
public:
    explicit named_capability_index(std::initializer_list<std::string_view> aliases);
    named_capability_index(const named_capability_index&) = default;
    named_capability_index(named_capability_index&& other) noexcept;
    named_capability_index& operator=(const named_capability_index& other);
    named_capability_index& operator=(named_capability_index&& other) noexcept;
    ~named_capability_index() = default;

    template <typename entries_type>
        requires requires(const entries_type& entries) { entries.size(); entries.begin()->alias_; }
    explicit named_capability_index(const entries_type& entries) {
        aliases_.reserve(entries.size());
        for (const auto& entry : entries) {
            add(entry.alias_);
        }
        seal();
    }

    [[nodiscard]] std::optional<std::size_t> find(std::string_view alias = default_capability_alias) const noexcept;

private:
    struct indexed_alias_type final {
        std::string alias_;
        std::size_t index_;
    };

    void add(std::string_view alias);
    void seal();

    std::vector<indexed_alias_type> aliases_;
    std::optional<std::size_t> default_index_;
};

template <typename client_type>
concept worker_bound_client = std::same_as<client_type, std::remove_cvref_t<client_type>> &&
    requires(const client_type& client) {
        { client.worker() } noexcept -> std::same_as<const worker_ref&>;
    };

// A binding borrows both inputs until installation. The host copies the
// alias, never the client, and validates affinity before publishing it.
class borrowed_client_installer final {
public:
    void operator()(router& target) &&;
    void operator()(test_app& target) &&;

private:
    friend class detail::borrowed_clients;
    template <worker_bound_client client_type>
    friend borrowed_client_installer bind_client(const client_type&, borrowed_text) noexcept;

    template <worker_bound_client client_type>
    borrowed_client_installer(const client_type& client, borrowed_text alias) noexcept :
        key_(type_key<client_type>()),
        client_(std::addressof(client)),
        worker_(client.worker().id()),
        alias_(alias) {}

    const void* key_;
    const void* client_;
    worker_id worker_;
    borrowed_text alias_;
};

template <worker_bound_client client_type>
[[nodiscard]] borrowed_client_installer bind_client(const client_type& client RUVIA_LIFETIMEBOUND, borrowed_text alias) noexcept {
    return borrowed_client_installer(client, alias);
}
template <worker_bound_client client_type>
[[nodiscard]] borrowed_client_installer bind_client(const client_type& client RUVIA_LIFETIMEBOUND) noexcept {
    return bind_client(client, default_capability_alias);
}
template <worker_bound_client client_type>
borrowed_client_installer bind_client(const client_type&&, borrowed_text = default_capability_alias) = delete;

// The worker belongs to the runtime and outlives every registry. Declared
// providers remain available until the dependent joins on normal shutdown.
struct worker_capability_context final {
    const worker_ref& worker_;
};

namespace detail {

struct worker_capability_slot;
struct compiled_worker_capabilities;

// Only the declared arguments are addressable during construction. Their
// positions were resolved by compile(), before any worker started.
struct worker_capability_inputs final {
    const worker_capability_slot* slots_;
    std::span<const std::size_t> providers_;

    [[nodiscard]] void* operator[](std::size_t index) const noexcept;
};

struct worker_capability_entry final {
    const void* key_;
    const void* factory_key_;
    std::shared_ptr<const void> factory_;
    std::span<const void* const> dependencies_;
    worker_instance (*create_)(const void*, const worker_capability_context&, worker_capability_inputs);
    void (*close_now_)(void*) noexcept;
    void (*validate_)(const void*, const worker_capability_catalog&){};
    task<void> (*connect_)(void*){};
    task<void> (*join_)(void*){};
};

using worker_capability_snapshot = std::shared_ptr<const std::vector<worker_capability_entry>>;

}  // namespace detail

// A validated topological order. Copies share immutable factories, not
// instances. Each runtime keeps its plan alive through reverse destruction.
class worker_capability_plan final {
public:
    worker_capability_plan() = default;

private:
    friend class worker_capability_catalog;
    friend class worker_capability_runtime;
    std::shared_ptr<const detail::compiled_worker_capabilities> program_;
};

// A value snapshot. Mutating a copy never changes its source or an existing
// plan. The same factory can construct one unique registry for each worker.
class worker_capability_catalog final {
public:
    template <typename registry_type, typename... providers, typename factory_type>
        requires std::same_as<registry_type, std::remove_cvref_t<registry_type>> &&
        std::same_as<std::invoke_result_t<const std::decay_t<factory_type>&, const worker_capability_context&, providers&...>, std::unique_ptr<registry_type>> &&
        requires(registry_type& registry) { { registry.close_now() } noexcept; }
    worker_capability_catalog& provide(factory_type&& factory) & RUVIA_LIFETIMEBOUND {
        using stored_type = std::decay_t<factory_type>;
        if (detail::is_null_callable(factory)) {
            throw std::invalid_argument("worker capability factory must not be empty");
        }
        static const std::array<const void*, sizeof...(providers)> dependencies{type_key<providers>()...};
        detail::worker_capability_entry entry{
            .key_ = type_key<registry_type>(),
            .factory_key_ = type_key<stored_type>(),
            .factory_ = std::make_shared<const stored_type>(std::forward<factory_type>(factory)),
            .dependencies_ = dependencies,
            .create_ = [](const void* raw, const worker_capability_context& context, [[maybe_unused]] detail::worker_capability_inputs inputs) {
            const auto& create = *static_cast<const stored_type*>(raw);
            return [&]<std::size_t... index>(std::index_sequence<index...>) {
                return detail::erase_worker_instance(std::invoke(create, context, *static_cast<providers*>(inputs[index])...));
            }(std::index_sequence_for<providers...>{});
        },
            .close_now_ = [](void* raw) noexcept {
            static_cast<registry_type*>(raw)->close_now();
        },
        };
        if constexpr (requires(const stored_type& value, const worker_capability_catalog& catalog) { value.validate_dependencies(catalog); }) {
            entry.validate_ = [](const void* raw, const worker_capability_catalog& catalog) {
                static_cast<const stored_type*>(raw)->validate_dependencies(catalog);
            };
        }
        if constexpr (requires(registry_type& value) { value.connect(); }) {
            entry.connect_ = [](void* raw) {
                return static_cast<registry_type*>(raw)->connect();
            };
        }
        if constexpr (requires(registry_type& value) { value.join_after_operations(); }) {
            entry.join_ = [](void* raw) {
                return static_cast<registry_type*>(raw)->join_after_operations();
            };
        } else if constexpr (requires(registry_type& value) { value.join(); }) {
            entry.join_ = [](void* raw) {
                return static_cast<registry_type*>(raw)->join();
            };
        }
        replace(std::move(entry));
        return *this;
    }

    template <typename registry_type>
    worker_capability_catalog& erase() & RUVIA_LIFETIMEBOUND {
        remove(type_key<registry_type>());
        return *this;
    }

    // For configuration-time checks only. Keep this snapshot unchanged
    // while borrowing the factory; runtimes never consult the catalog.
    template <typename registry_type, typename factory_type>
    [[nodiscard]] const factory_type* factory() const& RUVIA_LIFETIMEBOUND {
        const auto* entry = find(type_key<registry_type>());
        if (!entry) {
            return nullptr;
        }
        if (entry->factory_key_ != type_key<factory_type>()) {
            throw std::logic_error("worker capability has a different factory");
        }
        return static_cast<const factory_type*>(entry->factory_.get());
    }
    template <typename registry_type, typename factory_type>
    const factory_type* factory() const&& = delete;

    // Named installers build the complete next set before choosing its
    // dependencies. Replacing an alias preserves its registration position.
    template <typename registry_type, typename factory_type, typename definition_type>
    [[nodiscard]] std::vector<definition_type> updated_definitions(definition_type replacement) const {
        validate_capability_alias(replacement.alias_, "worker capability alias must not be empty");
        std::span<const definition_type> current;
        if (const auto* installed = factory<registry_type, factory_type>()) {
            current = installed->definitions_;
        }
        const auto match = std::ranges::find(current, replacement.alias_, &definition_type::alias_);
        std::vector<definition_type> next;
        next.reserve(current.size() + (match == current.end() ? 1U : 0U));
        for (auto it = current.begin(); it != current.end(); ++it) {
            if (it == match) {
                next.push_back(std::move(replacement));
            } else {
                next.push_back(*it);
            }
        }
        if (match == current.end()) {
            next.push_back(std::move(replacement));
        }
        return next;
    }

    template <typename installer_type>
        requires std::invocable<installer_type&&, worker_capability_catalog&>
    worker_capability_catalog& install(installer_type&& installer) & RUVIA_LIFETIMEBOUND {
        auto next = *this;
        std::invoke(std::forward<installer_type>(installer), next);
        entries_.swap(next.entries_);
        return *this;
    }

    [[nodiscard]] worker_capability_plan compile() const;

    // Compare snapshot identity and publish by swap only. The caller keeps
    // ownership of the replaced snapshot until after releasing its guard.
    [[nodiscard]] bool try_swap(const worker_capability_catalog& expected, worker_capability_catalog& replacement) noexcept;

private:
    [[nodiscard]] const detail::worker_capability_entry* find(const void* key) const noexcept;
    void replace(detail::worker_capability_entry entry);
    void remove(const void* key);

    detail::worker_capability_snapshot entries_;
};

namespace detail {

// Internal bridge hiding host CAS capability plumbing and borrowed-client
// binding behind the public capability_host / borrowed_capability_host concepts.
struct capability_host_access final {
    template <typename host_type>
    static void require_stopped(const host_type& host, const char* running_message = "cannot configure capability while host is running")
        requires requires { host.require_stopped(running_message); }
    {
        host.require_stopped(running_message);
    }

    template <typename host_type>
    [[nodiscard]] static worker_capability_catalog capabilities(const host_type& host)
        requires requires { { host.capabilities() } -> std::same_as<worker_capability_catalog>; }
    {
        return host.capabilities();
    }

    template <typename host_type>
    [[nodiscard]] static bool try_set_capabilities(host_type& host, const worker_capability_catalog& expected, worker_capability_catalog replacement)
        requires requires { { host.try_set_capabilities(expected, std::move(replacement)) } -> std::same_as<bool>; }
    {
        return host.try_set_capabilities(expected, std::move(replacement));
    }

    template <typename host_type>
    static void bind_borrowed_client(host_type& host, const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client)
        requires requires { host.bind_erased_client_extension(kind_key, client_worker, alias, client); }
    {
        (void)host.bind_erased_client_extension(kind_key, client_worker, alias, client);
    }
};

}  // namespace detail

template <typename host_type>
concept capability_host = requires(host_type& host, const host_type& const_host, const worker_capability_catalog& expected, worker_capability_catalog replacement) {
    detail::capability_host_access::capabilities(const_host);
    detail::capability_host_access::try_set_capabilities(host, expected, std::move(replacement));
};

template <typename host_type>
concept borrowed_capability_host = requires(host_type& host, const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) {
    detail::capability_host_access::bind_borrowed_client(host, kind_key, client_worker, alias, client);
};

// A pure change may be replayed if another writer wins publication. It
// always runs outside the host guard.
template <capability_host host_type, typename change_type>
    requires std::invocable<const change_type&, worker_capability_catalog&>
host_type& update_worker_capabilities(host_type& host, const change_type& change) {
    for (;;) {
        const auto snapshot = detail::capability_host_access::capabilities(host);
        auto next = snapshot;
        std::invoke(change, next);
        if (detail::capability_host_access::try_set_capabilities(host, snapshot, std::move(next))) {
            return host;
        }
    }
}

// One worker's independent lifecycle. Construct before startup; call start(),
// close_now() and stop() on the owning worker. stop() follows start() (even
// if interrupted); it must finish before destruction of a started runtime.
class worker_capability_runtime final : public worker_services_access<worker_capability_runtime> {
public:
    worker_capability_runtime(worker_ref worker, worker_capability_plan plan);
    ~worker_capability_runtime();
    worker_capability_runtime(const worker_capability_runtime&) = delete;
    worker_capability_runtime& operator=(const worker_capability_runtime&) = delete;

    [[nodiscard]] task<void> start() & RUVIA_LIFETIMEBOUND;
    void close_now() noexcept;
    [[nodiscard]] task<void> stop() & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] bool has_live_peer_dependencies() const noexcept;
    [[nodiscard]] worker_client_registry_view client_registries() const& noexcept RUVIA_LIFETIMEBOUND;
    worker_client_registry_view client_registries() const&& = delete;

private:
    friend class worker_services_access<worker_capability_runtime>;
    friend class detail::worker_capabilities;
    friend class worker_client_registry_view;
    enum class phase : std::uint8_t { created,
        starting,
        ready,
        stopping,
        stopped };

    [[nodiscard]] ruvia::worker_services services() const noexcept;
    [[nodiscard]] bool published() const noexcept;
    [[nodiscard]] void* find_registry(const void* key) const noexcept;
    [[nodiscard]] task<void> start_on_worker();
    [[nodiscard]] task<void> stop_on_worker();
    void close_registries(bool retain_providers) noexcept;
    void retire_immediately() noexcept;
    void destroy_registries() noexcept;

    worker_ref worker_;
    const worker_capability_context context_{worker_};
    worker_capability_plan plan_;
    std::vector<detail::worker_capability_slot> slots_;
    stop_source stop_source_;
    stop_token stop_token_{stop_source_.token()};
    mutable capability_scope operations_;
    capability_scope lifecycle_;
    phase phase_{phase::created};
};

}  // namespace ruvia
