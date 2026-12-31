#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

#include "ruvia/json_value.h"
#include "ruvia/model_schema.h"

namespace ruvia::detail {

// Only errors need staging. A later duplicate supersedes a failed conversion,
// and independent fields are diagnosed in declaration order.
template <typename model_type>
class model_field_errors final {
    enum class error : std::uint8_t { none,
        invalid_type,
        duplicate };
    std::optional<std::array<error, model_access::field_count<model_type>()>> errors_;

public:
    template <typename slot_type>
    void reject(slot_type& slot) {
        if (!errors_) {
            errors_.emplace();
        }
        (*errors_)[slot_type::index] = slot.is_present() ? error::duplicate : error::invalid_type;
        slot.mark_present_without_value();
    }

    template <typename report_type>
    void report(const model_type& model, const model_path& prefix, const report_type& add) const {
        if (!errors_) {
            return;
        }
        visit_model_fields(model, [&](const auto&, const auto& slot) {
            using field = std::remove_cvref_t<decltype(slot)>;
            const auto state = (*errors_)[field::index];
            if (state == error::duplicate) {
                add(model_path(prefix, slot.wire_name()), "duplicate", "is duplicated");
            } else if (state == error::invalid_type) {
                add(model_path(prefix, slot.wire_name()), "invalid_type", expected_type_name<typename field::value_type, field::binary_encoding>());
            }
        });
    }
};

template <std::size_t lo, std::size_t hi, typename visitor_type>
[[nodiscard]] bool dispatch_model_slot_index(std::size_t target, visitor_type& visitor) {
    if constexpr (hi - lo == 1) {
        return visitor.template operator()<lo>();
    } else if constexpr (hi - lo == 2) {
        return target == lo ? visitor.template operator()<lo>() : visitor.template operator()<lo + 1>();
    } else if constexpr (hi - lo <= 8) {
        const auto visit_slot = [&]<std::size_t offset>() -> bool {
            if constexpr (offset < hi - lo) {
                return visitor.template operator()<lo + offset>();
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
        return target < mid ? dispatch_model_slot_index<lo, mid>(target, visitor) : dispatch_model_slot_index<mid, hi>(target, visitor);
    }
}

template <typename model_type, bool fold_case = false, typename visitor_type, typename unknown_type>
[[nodiscard]] bool visit_model_slot_index(std::string_view key, visitor_type&& visitor, unknown_type&& unknown) {
    constexpr auto& names = model_wire_names_for<model_type, fold_case>;
    static_assert(names.valid_, "ambiguous model field names");
    if (const auto index = names.find(key)) {
        return dispatch_model_slot_index<0, model_access::field_count<model_type>()>(*index, visitor);
    }
    return unknown();
}

template <bool fold_case = false, typename model_type, typename visitor_type, typename unknown_type>
[[nodiscard]] bool visit_model_field_by_wire_name(model_type& model, std::string_view key, visitor_type&& visitor, unknown_type&& unknown) {
    return visit_model_slot_index<model_type, fold_case>(key, [&]<std::size_t index> {
        auto slot = model_access::slot<index>(model);
        return visitor(slot);
    }, unknown);
}

}  // namespace ruvia::detail
