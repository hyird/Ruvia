#pragma once

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/jwt.h"
#include "ruvia/model_json.h"

namespace ruvia {

template <ruvia_model claims_type>
class jwt_claims_value final {
public:
    jwt_claims_value(jwt_payload payload, claims_type claims) noexcept(std::is_nothrow_move_constructible_v<claims_type>) :
        payload_(std::move(payload)),
        claims_(std::move(claims)) {}
    jwt_claims_value(const jwt_claims_value&) = delete;
    jwt_claims_value& operator=(const jwt_claims_value&) = delete;
    jwt_claims_value(jwt_claims_value&&) noexcept(std::is_nothrow_move_constructible_v<claims_type>) = default;
    jwt_claims_value& operator=(jwt_claims_value&&) noexcept(std::is_nothrow_move_assignable_v<claims_type>) = default;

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

// Signs a JWT embedding all present fields of `custom_claims` (a RUVIA_MODEL,
// supporting numbers, booleans, arrays, nested objects, enums, UUIDs, etc.)
// alongside standard registered claims in `options`.
template <ruvia_model claims_type>
[[nodiscard]] tl::expected<std::string, jwt_error> sign_jwt_claims(const claims_type& custom_claims, const jwt_sign_options& options) {
    detail::json_wire_sink custom_members;
    std::vector<std::string_view> custom_names;
    detail::model::visit_serialized_fields(custom_claims, [&](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        custom_names.push_back(slot.wire_name());
        custom_members.append(detail::model::json_member_key<slot_type::wire_name_literal>(comma));
        if (kind == detail::model::serialized_field_kind::value) {
            detail::append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(custom_members, *slot.value());
        } else {
            custom_members.append(std::string_view("null"));
        }
    });
    return detail::sign_jwt_with_custom_members(std::move(custom_members).finish(), custom_names, options);
}

// Authenticates and verifies `options`, then parses and validates custom claims
// into `claims_type` (`RUVIA_MODEL`) under `parse_options` (exempting RFC 7519
// registered claims `iss`/`sub`/`aud`/`exp`/`nbf`/`iat`/`jti` at top-level when
// `reject_unknown_fields_` is enabled). Structural or validation failure on
// custom claims reports `jwt_error_code::invalid_payload` or `missing_claim`
// carrying structured `validation_issue` details in `jwt_error::issues()`.
template <ruvia_model claims_type>
[[nodiscard]] tl::expected<jwt_claims_value<claims_type>, jwt_error> verify_jwt_claims(const jwt_verify_options& options, model_parse_options parse_options = {}) {
    detail::validate_model_parse_options(parse_options);
    auto verified = detail::verify_jwt_with_raw_payload(options);
    if (!verified) {
        return tl::unexpected(std::move(verified).error());
    }
    auto& [payload, raw_json] = *verified;
    auto parsed = detail::parse_json_with_budget<claims_type>(raw_json, parse_options, {.ignore_top_level_unknown_ = &detail::jwt_is_reserved_claim, .expect_object_ = true});
    if (!parsed.has_value()) {
        auto error = std::move(parsed).error();
        std::string required_field;
        for (const auto& issue : error.issues()) {
            if (issue.code() == "required") {
                required_field.assign(issue.field());
                break;
            }
        }
        auto message = std::move(error).take_message();
        auto issues = std::move(error).take_issues();
        if (!required_field.empty()) {
            return tl::unexpected(jwt_error(jwt_error_code::missing_claim, std::string("missing required custom claim: ").append(required_field), std::move(issues)));
        }
        return tl::unexpected(jwt_error(jwt_error_code::invalid_payload, std::move(message), std::move(issues)));
    }
    return jwt_claims_value<claims_type>(std::move(payload), std::move(*parsed));
}

}  // namespace ruvia
