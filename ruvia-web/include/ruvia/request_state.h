#pragma once

#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>

#include "ruvia/lifetimebound.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class context;

namespace detail {

// Two kinds share one intrusive list but never answer each other's lookups.
// Only validators supply model arguments to route handlers. Hand-bound state
// of the same type must not satisfy a validated argument.
enum class request_binding_kind : std::uint8_t {
    validated_model,
    request_state,
};

class request_bindings;

struct request_binding_node final {
    const void* type_key_;
    const void* value_;
    request_binding_node* previous_;
    request_binding_kind kind_;
};

}  // namespace detail

// The RAII guard a binder holds for as long as the value must stay visible.
// Neither copyable nor movable: the node it owns is linked into an intrusive
// stack by address, so it must not be relocated, and its scope IS the binding's
// lifetime. Held in the binding coroutine's frame across co_await next().
template <typename t_type>
class request_state_binding final {
public:
    request_state_binding(const request_state_binding&) = delete;
    request_state_binding& operator=(const request_state_binding&) = delete;
    request_state_binding(request_state_binding&&) = delete;
    request_state_binding& operator=(request_state_binding&&) = delete;
    ~request_state_binding() noexcept;

private:
    friend class detail::request_bindings;

    request_state_binding(detail::request_bindings& bindings, const t_type& value, detail::request_binding_kind kind) noexcept;

    detail::request_bindings* bindings_;
    detail::request_binding_node node_;
};

namespace detail {

// context owns only the intrusive head. Every binder owns its value and its
// binding node, so nested next() calls form a naturally scoped, allocation-free
// stack that unwinds in strict LIFO order on success or failure. A binding is a
// capability visible only to its binder's downstream dynamic next() scope;
// upstream middleware cannot retain or observe it later.
class request_bindings final {
public:
    request_bindings() noexcept = default;
    ~request_bindings() noexcept {
        if (head_ != nullptr) {
            std::terminate();
        }
    }
    request_bindings(const request_bindings&) = delete;
    request_bindings& operator=(const request_bindings&) = delete;

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>* try_find(request_binding_kind kind) const noexcept {
        const auto* node_value = find_node<t_type>(kind);
        return node_value == nullptr ? nullptr : static_cast<const std::remove_cvref_t<t_type>*>(node_value->value_);
    }

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& get_validated() const {
        return find_required<t_type>(request_binding_kind::validated_model, "validated request model is not available");
    }
    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>* try_get_state() const noexcept {
        return try_find<t_type>(request_binding_kind::request_state);
    }

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& get_state() const {
        return find_required<t_type>(request_binding_kind::request_state, "request state is not bound for this type");
    }

    template <typename t_type>
    [[nodiscard]] request_state_binding<t_type> bind_validated(const t_type& value) {
        return request_state_binding<t_type>(*this, value, request_binding_kind::validated_model);
    }
    template <typename t_type>
        requires(!std::is_lvalue_reference_v<t_type>)
    request_state_binding<std::remove_cvref_t<t_type>> bind_validated(t_type&&) = delete;

    template <typename t_type>
    [[nodiscard]] request_state_binding<t_type> bind_state(const t_type& value) {
        return request_state_binding<t_type>(*this, value, request_binding_kind::request_state);
    }
    template <typename t_type>
        requires(!std::is_lvalue_reference_v<t_type>)
    request_state_binding<std::remove_cvref_t<t_type>> bind_state(t_type&&) = delete;

private:
    template <typename t_type>
    friend class ::ruvia::request_state_binding;
    void push(request_binding_node& node_value) noexcept {
        node_value.previous_ = head_;
        head_ = &node_value;
    }

    void pop(request_binding_node& node_value) noexcept {
        if (head_ != &node_value) {
            std::terminate();
        }
        head_ = node_value.previous_;
    }

    template <typename t_type>
    [[nodiscard]] const request_binding_node* find_node(request_binding_kind kind) const noexcept {
        const auto* key = type_key<std::remove_cvref_t<t_type>>();
        for (auto* node_value = head_; node_value != nullptr; node_value = node_value->previous_) {
            if (node_value->type_key_ == key && node_value->kind_ == kind) {
                return node_value;
            }
        }
        return nullptr;
    }

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& find_required(request_binding_kind kind, const char* missing_message) const {
        const auto* found = try_find<t_type>(kind);
        if (found == nullptr) {
            throw std::logic_error(missing_message);
        }
        return *found;
    }

    request_binding_node* head_{nullptr};
};

}  // namespace detail

template <typename t_type>
request_state_binding<t_type>::request_state_binding(detail::request_bindings& bindings, const t_type& value, detail::request_binding_kind kind) noexcept :
    bindings_(&bindings),
    node_{type_key<t_type>(), std::addressof(value), nullptr, kind} {
    bindings_->push(node_);
}

template <typename t_type>
request_state_binding<t_type>::~request_state_binding() noexcept {
    bindings_->pop(node_);
}

// Scoped request-local typed binding surface returned by context::state() and
// upgraded_context::state().
class request_state final {
public:
    request_state() noexcept = default;
    request_state(const request_state&) = delete;
    request_state& operator=(const request_state&) = delete;
    request_state(request_state&&) = delete;
    request_state& operator=(request_state&&) = delete;

    template <typename t_type>
    [[nodiscard]] request_state_binding<t_type> bind(const t_type& value) & {
        return bindings_.bind_state(value);
    }
    template <typename t_type>
        requires(!std::is_lvalue_reference_v<t_type>)
    request_state_binding<std::remove_cvref_t<t_type>> bind(t_type&&) & = delete;

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>* try_get() const& noexcept RUVIA_LIFETIMEBOUND {
        return bindings_.template try_get_state<t_type>();
    }
    template <typename t_type>
    const std::remove_cvref_t<t_type>* try_get() const&& = delete;

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& get() const& RUVIA_LIFETIMEBOUND {
        return bindings_.template get_state<t_type>();
    }
    template <typename t_type>
    const std::remove_cvref_t<t_type>& get() const&& = delete;

private:
    friend class context;
    detail::request_bindings bindings_;
};

}  // namespace ruvia
