#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "ruvia/model_schema.h"

namespace ruvia::detail::model {

enum class parse_slot_state : std::uint8_t {
    absent,
    valid,
    invalid_type,
    duplicate,
    element_invalid,
};

[[nodiscard]] constexpr std::uint64_t hash_model_wire_key(std::string_view key) noexcept {
    const std::size_t n = key.size();
    if (n == 0) {
        return 0;
    }
    const auto b0 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[0]));
    const auto b1 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n >> 1]));
    const auto b2 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[(n - 1) >> 1]));
    const auto b3 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n > 1 ? n - 2 : 0]));
    const auto b4 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n - 1]));
    std::uint64_t x = (static_cast<std::uint64_t>(n) << 40) | (b0 << 32) | (b1 << 24) | (b2 << 16) | (b3 << 8) | b4;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

struct model_wire_key_bucket final {
    std::string_view key_{};
    std::uint32_t tag_{0};
    std::uint16_t slot_index_{0xFFFFU};
};

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval std::size_t count_model_wire_keys() {
    std::size_t total = 0;
    ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
        ++total;
    })),
        ...);
    return total;
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval auto make_model_wire_key_table() {
    constexpr std::size_t total = count_model_wire_keys<model_naming, descriptor_types...>();
    constexpr std::size_t capacity = std::bit_ceil(total * 2 < 4 ? std::size_t{4} : total * 2);
    std::array<model_wire_key_bucket, capacity> table{};
    constexpr std::size_t mask = capacity - 1;
    const auto insert = [&](std::string_view key, std::uint16_t slot_index) {
        const std::uint64_t h = hash_model_wire_key(key);
        const auto tag = static_cast<std::uint32_t>(h >> 32);
        for (std::size_t idx = static_cast<std::size_t>(h) & mask;; idx = (idx + 1) & mask) {
            if (table[idx].slot_index_ == 0xFFFFU) {
                table[idx] = model_wire_key_bucket{key, tag, slot_index};
                return;
            }
        }
    };
    std::uint16_t current_slot = 0;
    (([&] {
        insert(descriptor_types::template effective_wire_name_value<model_naming>.view(), current_slot);
        descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
            insert(alias, current_slot);
        });
        ++current_slot;
    }()),
        ...);
    return table;
}

template <naming_convention model_naming, typename... descriptor_types>
inline constexpr auto model_wire_key_table = make_model_wire_key_table<model_naming, descriptor_types...>();

template <std::size_t lo, std::size_t hi, typename model_type, typename visitor_type>
[[nodiscard]] bool dispatch_model_slot_index(std::size_t target, model_type& model, visitor_type& visitor) {
    if constexpr (hi - lo == 1) {
        auto slot = model_access::slot<lo>(model);
        return visitor(slot);
    } else if constexpr (hi - lo == 2) {
        if (target == lo) {
            auto slot = model_access::slot<lo>(model);
            return visitor(slot);
        }
        auto slot = model_access::slot<lo + 1>(model);
        return visitor(slot);
    } else if constexpr (hi - lo <= 8) {
        const auto visit_slot = [&]<std::size_t offset>() -> bool {
            if constexpr (offset < hi - lo) {
                auto slot = model_access::slot<lo + offset>(model);
                return visitor(slot);
            } else {
                return false;
            }
        };
        switch (target - lo) {
            case 0:
                return visit_slot.template operator()<0>();
            case 1:
                return visit_slot.template operator()<1>();
            case 2:
                return visit_slot.template operator()<2>();
            case 3:
                return visit_slot.template operator()<3>();
            case 4:
                return visit_slot.template operator()<4>();
            case 5:
                return visit_slot.template operator()<5>();
            case 6:
                return visit_slot.template operator()<6>();
            default:
                return visit_slot.template operator()<7>();
        }
    } else {
        constexpr std::size_t mid = lo + (hi - lo) / 2;
        return target < mid ? dispatch_model_slot_index<lo, mid>(target, model, visitor) : dispatch_model_slot_index<mid, hi>(target, model, visitor);
    }
}

template <typename model_type, typename... descriptor_types, typename visitor_type>
[[nodiscard]] bool visit_model_field_by_wire_name(model_type& model, model_schema<descriptor_types...>, std::string_view wire_name, bool& visit_result, visitor_type&& visitor) {
    if constexpr (sizeof...(descriptor_types) == 0) {
        return false;
    } else {
        constexpr auto naming = std::remove_cvref_t<model_type>::ruvia_model_naming;
        const auto& table = model_wire_key_table<naming, descriptor_types...>;
        constexpr std::size_t mask = std::tuple_size_v<std::remove_cvref_t<decltype(table)>> - 1;
        const std::uint64_t h = hash_model_wire_key(wire_name);
        const auto tag = static_cast<std::uint32_t>(h >> 32);
        for (std::size_t idx = static_cast<std::size_t>(h) & mask;; idx = (idx + 1) & mask) {
            const auto& bucket = table[idx];
            if (bucket.slot_index_ == 0xFFFFU) {
                return false;
            }
            if (bucket.tag_ == tag && bucket.key_ == wire_name) {
                auto& visitor_ref = visitor;
                visit_result = dispatch_model_slot_index<0, sizeof...(descriptor_types)>(bucket.slot_index_, model, visitor_ref);
                return true;
            }
        }
    }
}

}  // namespace ruvia::detail::model
