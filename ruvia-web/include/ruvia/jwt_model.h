#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/context.h"
#include "ruvia/jwt.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/task.h"

namespace ruvia {

namespace detail {

template <typename claims_type>
concept jwt_input_claims = ruvia_model<claims_type> && model_input_field<claims_type>;

}  // namespace detail

template <detail::jwt_input_claims claims_type>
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
    detail::visit_serialized_fields(custom_claims, [&](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        custom_names.push_back(slot.wire_name());
        custom_members.append(detail::json_member_key<slot_type::wire_name_literal>(comma));
        if (kind == detail::serialized_field_kind::value) {
            detail::append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(custom_members, *slot.value());
        } else {
            custom_members.append(std::string_view("null"));
        }
    });
    return detail::sign_jwt_with_custom_members(std::move(custom_members).finish(), custom_names, options);
}

namespace detail {

using verified_jwt = tl::expected<std::pair<jwt_payload, std::string>, jwt_error>;

template <jwt_input_claims claims_type>
[[nodiscard]] tl::expected<jwt_claims_value<claims_type>, jwt_error> parse_jwt_claims(verified_jwt&& verified, const model_parse_options& parse_options) {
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

}  // namespace detail

// Authenticate before parsing the typed claims. Registered claims are exempt
// from reject_unknown_fields_ at the top level. Validation failures preserve
// structured issues and distinguish missing claims from invalid payloads.
template <detail::jwt_input_claims claims_type>
[[nodiscard]] tl::expected<jwt_claims_value<claims_type>, jwt_error> verify_jwt_claims(const jwt_verify_options& options, model_parse_options parse_options = {}) {
    detail::validate_model_parse_options(parse_options);
    return detail::parse_jwt_claims<claims_type>(detail::verify_jwt_with_raw_payload(options), parse_options);
}

struct jwt_auth_hmac_key final {
    jwt_hmac_algorithm algorithm_{jwt_hmac_algorithm::hs256};
    std::string secret_{};
    std::string key_id_{};
};

struct jwt_auth_public_key final {
    asymmetric_signature_algorithm algorithm_{asymmetric_signature_algorithm::rs256};
    std::string public_key_pem_{};
    std::string key_id_{};
};

using jwt_auth_key = std::variant<jwt_auth_hmac_key, jwt_auth_public_key>;

struct jwt_auth_config final {
    std::vector<jwt_auth_key> keys_{};
    std::string issuer_{};
    std::string subject_{};
    std::string audience_{};
    std::vector<std::string> audiences_{};
    std::chrono::seconds leeway_{0};
    jwt_expiration_claim_policy expiration_claim_{jwt_expiration_claim_policy::require};
    std::size_t max_token_bytes_{default_max_jwt_token_bytes};
    model_parse_options parse_options_{};
    std::string header_name_{"Authorization"};
    std::string scheme_{"Bearer"};
    std::string realm_{};
    bool allow_query_token_{false};
    std::string query_param_name_{"access_token"};
};

namespace detail {

struct jwt_auth_state;
[[nodiscard]] std::shared_ptr<const jwt_auth_state> prepare_jwt_auth(jwt_auth_config config);
[[nodiscard]] verified_jwt verify_jwt_request(const jwt_auth_state& state, const context& c);
[[nodiscard]] task<void> reject_jwt_request(const jwt_auth_state& state, context& c, const jwt_error& error);

}  // namespace detail

// Reusable Bearer JWT authentication middleware. When `claims_type` is `void`,
// verifies registered JWT claims and binds `jwt_payload` into `c.state()`.
// When `claims_type` is a `RUVIA_MODEL`, verifies and parses typed custom
// claims and binds `jwt_claims_value<claims_type>` into `c.state()`.
// Missing, repeated, or invalid tokens respond 401 with WWW-Authenticate.
template <typename claims_type = void>
    requires(std::is_void_v<claims_type> || detail::jwt_input_claims<claims_type>)
class jwt_auth_middleware final {
public:
    explicit jwt_auth_middleware(jwt_auth_config config) :
        parse_options_(config.parse_options_),
        state_(detail::prepare_jwt_auth(std::move(config))) {}

    jwt_auth_middleware(const jwt_auth_middleware&) = default;
    jwt_auth_middleware& operator=(const jwt_auth_middleware&) = delete;
    jwt_auth_middleware& operator=(jwt_auth_middleware&&) = delete;

    [[nodiscard]] task<void> invoke(context& c, next& next_value) const {
        return authenticate(*this, c, next_value);
    }

private:
    [[nodiscard]] static task<void> authenticate(jwt_auth_middleware policy, context& c, next& next_value) {
        auto verified = policy.verify(c);
        if (!verified) {
            co_await detail::reject_jwt_request(*policy.state_, c, verified.error());
            co_return;
        }
        if constexpr (std::is_void_v<claims_type>) {
            const auto binding = c.state().bind(*verified);
            co_await next_value();
        } else {
            const auto claims_binding = c.state().bind(*verified);
            const auto payload_binding = c.state().bind(verified->payload());
            co_await next_value();
        }
    }

    [[nodiscard]] auto verify(const context& c) const {
        auto result = detail::verify_jwt_request(*state_, c);
        if constexpr (std::is_void_v<claims_type>) {
            return std::move(result).map([](auto&& verified) {
                return std::move(verified.first);
            });
        } else {
            return detail::parse_jwt_claims<claims_type>(std::move(result), parse_options_);
        }
    }

    model_parse_options parse_options_;
    std::shared_ptr<const detail::jwt_auth_state> state_;
};

[[nodiscard]] inline const jwt_payload* try_jwt_payload(const context& c RUVIA_LIFETIMEBOUND) noexcept {
    return c.state().try_get<jwt_payload>();
}
[[nodiscard]] inline const jwt_payload* try_jwt_payload(const upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept {
    return c.state().try_get<jwt_payload>();
}
const jwt_payload* try_jwt_payload(const context&&) = delete;
const jwt_payload* try_jwt_payload(const upgraded_context&&) = delete;

template <detail::jwt_input_claims claims_type>
[[nodiscard]] inline const jwt_claims_value<claims_type>* try_jwt_claims(const context& c RUVIA_LIFETIMEBOUND) noexcept {
    return c.state().try_get<jwt_claims_value<claims_type>>();
}
template <detail::jwt_input_claims claims_type>
[[nodiscard]] inline const jwt_claims_value<claims_type>* try_jwt_claims(const upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept {
    return c.state().try_get<jwt_claims_value<claims_type>>();
}
template <detail::jwt_input_claims claims_type>
const jwt_claims_value<claims_type>* try_jwt_claims(const context&&) = delete;
template <detail::jwt_input_claims claims_type>
const jwt_claims_value<claims_type>* try_jwt_claims(const upgraded_context&&) = delete;

}  // namespace ruvia
