#pragma once

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/jwt.h"
#include "ruvia/model_json.h"

namespace ruvia {

template <typename claims_type>
class jwt_claims_value final {
public:
    jwt_claims_value(jwt_payload payload, claims_type claims) noexcept(std::is_nothrow_move_constructible_v<claims_type>) :
        payload_(std::move(payload)),
        claims_(std::move(claims)) {}
    jwt_claims_value(const jwt_claims_value&) = delete;
    jwt_claims_value& operator=(const jwt_claims_value&) = delete;
    jwt_claims_value(jwt_claims_value&&) noexcept(std::is_nothrow_move_constructible_v<claims_type>) = default;
    jwt_claims_value& operator=(jwt_claims_value&&) = delete;

    [[nodiscard]] const jwt_payload& payload() const& noexcept RUVIA_LIFETIMEBOUND {
        return payload_;
    }
    const jwt_payload& payload() const&& = delete;
    [[nodiscard]] jwt_payload take_payload() && noexcept {
        return std::move(payload_);
    }

    [[nodiscard]] const claims_type& claims() const& noexcept RUVIA_LIFETIMEBOUND {
        return claims_;
    }
    const claims_type& claims() const&& = delete;
    [[nodiscard]] claims_type take_claims() && noexcept(std::is_nothrow_move_constructible_v<claims_type>) {
        return std::move(claims_);
    }

private:
    jwt_payload payload_;
    claims_type claims_;
};

template <typename claims_type>
class jwt_claims_result final {
public:
    using value_type = jwt_claims_value<claims_type>;

    explicit jwt_claims_result(value_type value) noexcept(std::is_nothrow_move_constructible_v<claims_type>) :
        state_(std::in_place_type<value_type>, std::move(value)) {}
    explicit jwt_claims_result(jwt_error_code code) noexcept :
        state_(std::in_place_type<jwt_error_code>, code) {}
    jwt_claims_result(const jwt_claims_result&) = delete;
    jwt_claims_result& operator=(const jwt_claims_result&) = delete;
    jwt_claims_result(jwt_claims_result&&) noexcept(std::is_nothrow_move_constructible_v<claims_type>) = default;
    jwt_claims_result& operator=(jwt_claims_result&&) = delete;

    [[nodiscard]] bool has_value() const noexcept {
        return std::holds_alternative<value_type>(state_);
    }
    [[nodiscard]] std::optional<jwt_error_code> error() const noexcept {
        if (const auto* code = std::get_if<jwt_error_code>(&state_)) {
            return *code;
        }
        return std::nullopt;
    }
    [[nodiscard]] const value_type& value() const& RUVIA_LIFETIMEBOUND {
        const auto* stored = std::get_if<value_type>(&state_);
        if (stored == nullptr) {
            throw std::logic_error("JWT claims result holds an error, not a value");
        }
        return *stored;
    }
    const value_type& value() const&& = delete;
    [[nodiscard]] value_type take_value() && {
        auto* stored = std::get_if<value_type>(&state_);
        if (stored == nullptr) {
            throw std::logic_error("JWT claims result holds an error, not a value");
        }
        return std::move(*stored);
    }

private:
    std::variant<value_type, jwt_error_code> state_;
};

// Signs a JWT embedding all present fields of `custom_claims` (a RUVIA_MODEL,
// supporting numbers, booleans, arrays, nested objects, enums, UUIDs, etc.)
// alongside standard registered claims in `options`. Throws std::invalid_argument
// if any field in `custom_claims` uses a reserved JWT claim name or duplicates `options.claims_`.
template <typename claims_type>
    requires detail::is_model<claims_type>
[[nodiscard]] std::string sign_jwt_claims(const claims_type& custom_claims, const jwt_sign_options& options) {
    std::string custom_members;
    custom_members.reserve(detail::model_json_access::size_hint(custom_claims));
    std::vector<std::string_view> custom_names;
    detail::model::visit_serialized_fields(custom_claims, [&](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        custom_names.push_back(slot.wire_name());
        custom_members.append(slot.json_member_key(comma));
        if (kind == detail::model::serialized_field_kind::value) {
            detail::append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(custom_members, *slot.value());
        } else {
            custom_members.append(std::string_view("null"));
        }
    });
    return detail::sign_jwt_with_custom_members(custom_members, custom_names, options);
}

// Authenticates and verifies `options`, then parses and validates custom claims
// into `claims_type` (`RUVIA_MODEL`). Structural or validation failure on custom
// claims reports `jwt_error_code::invalid_payload` or `missing_claim`.
template <typename claims_type>
    requires detail::is_model<claims_type>
[[nodiscard]] jwt_claims_result<claims_type> verify_jwt_claims(const jwt_verify_options& options) {
    auto verified = detail::verify_jwt_with_raw_payload(options);
    if (!verified) {
        return jwt_claims_result<claims_type>(verified.error());
    }
    auto& [payload, raw_json] = *verified;
    auto parsed = parse_json<claims_type>(raw_json);
    if (!parsed.has_value()) {
        for (const auto& issue : parsed.error().issues()) {
            if (issue.code() == "required") {
                return jwt_claims_result<claims_type>(jwt_error_code::missing_claim);
            }
        }
        return jwt_claims_result<claims_type>(jwt_error_code::invalid_payload);
    }
    return jwt_claims_result<claims_type>(jwt_claims_value<claims_type>(std::move(payload), std::move(parsed).take_value()));
}

}  // namespace ruvia
