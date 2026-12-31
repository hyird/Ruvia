#pragma once

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace ruvia::detail {

// A result keeps its status independently of its payload. A live void
// alternative is a unit, not the consumed state. Select alternatives by
// position: a value can have the same type as an error or a rejected item.
template <typename... types>
class result_payload final {
    struct consumed final {};
    using storage_type = std::variant<std::conditional_t<std::is_void_v<types>, std::monostate, types>..., consumed>;
    template <std::size_t index>
    using alternative = std::variant_alternative_t<index, storage_type>;

public:
    template <std::size_t index, typename... args_type>
    explicit result_payload(std::in_place_index_t<index> tag, args_type&&... args) noexcept(std::is_nothrow_constructible_v<alternative<index>, args_type&&...>) :
        storage_(tag, std::forward<args_type>(args)...) {}

    result_payload(const result_payload&) = default;
    result_payload(result_payload&& other) noexcept(std::is_nothrow_move_constructible_v<storage_type>) :
        storage_(std::move(other.storage_)) {
        other.storage_.template emplace<consumed>();
    }
    result_payload& operator=(const result_payload&) = delete;
    result_payload& operator=(result_payload&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return !std::holds_alternative<consumed>(storage_);
    }

    template <std::size_t index = 0>
    [[nodiscard]] const auto* get_if() const& noexcept {
        return std::get_if<index>(&storage_);
    }

    template <std::size_t index = 0>
    [[nodiscard]] const auto& value() const& {
        return require<index>(storage_);
    }

    template <std::size_t index = 0>
    [[nodiscard]] alternative<index> take() && {
        auto& value = require<index>(storage_);
        // Construct the return object directly. Even during stack unwinding,
        // retire the source only if that construction succeeded.
        const consume_on_return<alternative<index>> commit{storage_};
        return alternative<index>(std::move(value));
    }

private:
    template <std::size_t index>
    [[nodiscard]] static auto& require(auto& storage) {
        if (auto* value = std::get_if<index>(&storage)) {
            return *value;
        }
        throw std::logic_error("result payload is absent or already consumed");
    }

    template <typename moved_type>
    struct consume_on_return final {
        explicit consume_on_return(storage_type& storage) noexcept :
            storage_(storage) {}
        consume_on_return(const consume_on_return&) = delete;
        consume_on_return& operator=(const consume_on_return&) = delete;
        ~consume_on_return() {
            if (std::is_nothrow_move_constructible_v<moved_type> || std::uncaught_exceptions() == exceptions_) {
                storage_.template emplace<consumed>();
            }
        }
        storage_type& storage_;
        const int exceptions_{std::is_nothrow_move_constructible_v<moved_type> ? 0 : std::uncaught_exceptions()};
    };

    storage_type storage_;
};

}  // namespace ruvia::detail
