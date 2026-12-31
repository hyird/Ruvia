#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/middleware.h"
#include "ruvia/worker_services.h"

namespace ruvia::detail {

template <typename middleware_type>
concept host_middleware = middleware<middleware_type> && std::same_as<middleware_type, std::remove_cv_t<middleware_type>> &&
    !is_model_validator_modifier<middleware_type> && !declares_body_limit<middleware_type>;

template <typename middleware_type, typename... args_types>
concept host_middleware_factory = host_middleware<middleware_type> &&
    (std::constructible_from<std::decay_t<args_types>, args_types&&> && ...) &&
    std::constructible_from<middleware_type, const std::decay_t<args_types>&...>;

template <typename value_type>
concept host_middleware_value = host_middleware<std::remove_cvref_t<value_type>> &&
    std::copy_constructible<std::remove_cvref_t<value_type>> && std::constructible_from<std::remove_cvref_t<value_type>, value_type&&>;

// A declaration owns only an immutable argument snapshot. Group inheritance
// shares the snapshot, never the worker instances created from it.
class middleware_definition final {
    struct operations final {
        worker_instance (*create_)(const void*);
        route_middleware::invoke_type invoke_;
        std::size_t body_limit_{};
        bool uses_route_rate_limit_{};
        bool runs_on_unmatched_requests_{};
    };

    template <middleware middleware_type>
    [[nodiscard]] static task<void> invoke(void* target, context& request, next& downstream) {
        using method = task<void> (middleware_type::*)(context&, next&);
        using const_method = task<void> (middleware_type::*)(context&, next&) const;
        if constexpr (requires { static_cast<method>(&middleware_type::invoke); }) {
            constexpr auto call = static_cast<method>(&middleware_type::invoke);
            return (static_cast<middleware_type*>(target)->*call)(request, downstream);
        } else {
            constexpr auto call = static_cast<const_method>(&middleware_type::invoke);
            return (static_cast<const middleware_type*>(target)->*call)(request, downstream);
        }
    }

    template <middleware middleware_type, typename tuple_type>
    [[nodiscard]] static worker_instance create(const void* args) {
        if constexpr (std::tuple_size_v<tuple_type> == 0) {
            return erase_worker_instance(std::make_unique<middleware_type>());
        } else {
            return std::apply([](const auto&... values) {
                return erase_worker_instance(std::make_unique<middleware_type>(values...));
            }, *static_cast<const tuple_type*>(args));
        }
    }

    template <middleware middleware_type, typename tuple_type>
    static constexpr operations ops = [] {
        operations result{&create<middleware_type, tuple_type>, &invoke<middleware_type>};
        if constexpr (declares_body_limit<middleware_type>) {
            result.body_limit_ = middleware_type::ruvia_request_body_limit_bytes;
        }
        if constexpr (requires { middleware_type::ruvia_uses_route_rate_limit; }) {
            result.uses_route_rate_limit_ = middleware_type::ruvia_uses_route_rate_limit;
        }
        if constexpr (requires { middleware_type::ruvia_runs_on_unmatched_requests; }) {
            result.runs_on_unmatched_requests_ = middleware_type::ruvia_runs_on_unmatched_requests;
        }
        return result;
    }();

    middleware_definition(const operations& methods, std::shared_ptr<const void> args) noexcept :
        ops_(&methods),
        args_(std::move(args)) {}

public:
    template <middleware middleware_type, typename... args_types>
    [[nodiscard]] static middleware_definition make(args_types&&... args) {
        using tuple_type = std::tuple<std::decay_t<args_types>...>;
        if constexpr (sizeof...(args_types) == 0) {
            return {ops<middleware_type, tuple_type>, {}};
        } else {
            return {ops<middleware_type, tuple_type>, std::make_shared<const tuple_type>(std::forward<args_types>(args)...)};
        }
    }

    template <typename value_type>
    [[nodiscard]] static middleware_definition from_value(value_type&& value) {
        using type = std::remove_cvref_t<value_type>;
        // An empty type may still have observable copy or default construction.
        if constexpr (std::is_empty_v<type> && std::is_trivially_default_constructible_v<type> &&
            std::is_trivially_constructible_v<type, value_type&&> && std::is_trivially_copy_constructible_v<type> && std::is_trivially_destructible_v<type>) {
            return make<type>();
        } else {
            return make<type>(std::forward<value_type>(value));
        }
    }

    [[nodiscard]] worker_instance create() const {
        return ops_->create_(args_.get());
    }
    [[nodiscard]] route_middleware bind(void* instance) const noexcept {
        return route_middleware::from_raw(instance, ops_->invoke_);
    }
    [[nodiscard]] std::size_t request_body_limit() const noexcept {
        return ops_->body_limit_;
    }
    [[nodiscard]] bool uses_route_rate_limit() const noexcept {
        return ops_->uses_route_rate_limit_;
    }
    [[nodiscard]] bool runs_on_unmatched_requests() const noexcept {
        return ops_->runs_on_unmatched_requests_;
    }

private:
    const operations* ops_;
    std::shared_ptr<const void> args_;
};

struct host_middleware_registration final {
    std::string prefix_;
    middleware_definition definition_;
};

}  // namespace ruvia::detail
