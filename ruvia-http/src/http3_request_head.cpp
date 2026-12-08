#include "ruvia/http3_request_head.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_field_validation.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"

namespace ruvia {

http3_request_head::http3_request_head(http_stream_id stream_id, std::string storage, std::vector<field_slice> fields, bool stream_ended, bool early_data) :
    storage_(std::move(storage)),
    fields_(std::move(fields)),
    stream_id_(stream_id),
    stream_ended_(stream_ended),
    early_data_(early_data) {}

std::optional<http3_request_head> http3_request_head::try_parse(http_stream_id stream_id, std::string storage, std::vector<field_slice> fields, bool stream_ended, bool early_data, http_request_target_policy target_policy) {
    http3_request_head head(stream_id, std::move(storage), std::move(fields), stream_ended, early_data);
    if (!head.validate(target_policy)) {
        return std::nullopt;
    }
    return head;
}

std::string_view http3_request_head::field_name(std::uint32_t index) const noexcept {
    if (index == absent) {
        return {};
    }
    const auto& slice = fields_[index];
    return std::string_view(storage_).substr(slice.name_offset_, slice.name_size_);
}

std::string_view http3_request_head::field_value(std::uint32_t index) const noexcept {
    if (index == absent) {
        return {};
    }
    const auto& slice = fields_[index];
    return std::string_view(storage_).substr(slice.value_offset_, slice.value_size_);
}

std::string_view http3_request_head::method() const& noexcept {
    return field_value(method_);
}

std::string_view http3_request_head::scheme() const& noexcept {
    return field_value(scheme_);
}

std::string_view http3_request_head::authority() const& noexcept {
    return field_value(authority_);
}

std::string_view http3_request_head::path() const& noexcept {
    return field_value(path_);
}

std::string_view http3_request_head::protocol() const& noexcept {
    return field_value(protocol_);
}

bool http3_request_head::connect() const noexcept {
    return classify_http_method(method()) == http_known_method::connect;
}

bool http3_request_head::validate(http_request_target_policy target_policy) {
    if (!detail::is_valid_http_request_target_policy(target_policy) || fields_.size() > (std::numeric_limits<std::uint16_t>::max)()) {
        return false;
    }
    detail::request_field_state request_fields{detail::request_field_framing::binary};
    detail::http_content_length_state content_length;
    bool regular_seen = false;
    const auto assign_pseudo = [](std::uint32_t& slot, std::uint32_t index) noexcept {
        if (slot != absent) {
            return false;
        }
        slot = index;
        return true;
    };

    for (std::uint32_t index = 0; index < fields_.size(); ++index) {
        const auto name = field_name(index);
        const auto value = field_value(index);
        if (!name.empty() && name.front() == ':') {
            // RFC 9114 §4.3: pseudo-header fields precede every regular field.
            if (regular_seen) {
                return false;
            }
            bool assigned = false;
            if (name == ":method") {
                assigned = is_valid_http_method_token(value) && assign_pseudo(method_, index);
            } else if (name == ":scheme") {
                assigned = detail::is_valid_uri_scheme(value) && assign_pseudo(scheme_, index);
            } else if (name == ":authority") {
                assigned = assign_pseudo(authority_, index);
            } else if (name == ":path") {
                assigned = !value.empty() && assign_pseudo(path_, index);
            } else if (name == ":protocol") {
                assigned = is_valid_http_header_name(value) && assign_pseudo(protocol_, index);
            }
            if (!assigned) {
                return false;
            }
            continue;
        }
        regular_seen = true;
        if (!detail::is_valid_binary_field_name(name) || !is_valid_http_header_value(value) || detail::is_forbidden_http_binary_connection_field(name)) {
            return false;
        }
        const auto kind = detail::classify_http_field(name);
        if (detail::validate_request_field(kind, value, http_field_list_role::recipient, request_fields) != detail::request_field_status::ok) {
            return false;
        }
        switch (kind) {
            case detail::http_field_kind::host:
                host_ = index;
                break;
            case detail::http_field_kind::cookie: {
                if (first_cookie_ == absent) {
                    if (value.empty()) {
                        continue;
                    }
                    if (value.size() > max_http_header_bytes) {
                        return false;
                    }
                    first_cookie_ = index;
                } else if (!detail::append_binary_cookie_crumb(cookie_, value, field_value(first_cookie_))) {
                    return false;
                }
                continue;
            }
            case detail::http_field_kind::expect:
                // An extensible list: unsupported members stay for the Web
                // product's 417 policy.
                expectations_.update(value);
                break;
            case detail::http_field_kind::content_length:
                if (content_length.parse_field(value) != detail::http_content_length_parse_status::ok) {
                    return false;
                }
                break;
            default:
                break;
        }
        if (regular_.empty()) {
            regular_.reserve(fields_.size() - index);
        }
        regular_.push_back(regular_field{index, kind});
    }

    if (method_ == absent) {
        return false;
    }
    const auto method_value = method();
    const auto known_method = classify_http_method(method_value);
    const bool connect_method = known_method == http_known_method::connect;
    const auto scheme_value = scheme();
    const auto path_value = path();
    const auto authority_value = authority();
    const bool has_authority = authority_ != absent;

    if (connect_method && protocol_ == absent) {
        // RFC 9114 §4.4: CONNECT names only its authority.
        const auto parsed = parse_http_authority(authority_value);
        if (scheme_ != absent || path_ != absent || !has_authority || !parsed || parsed->port_kind() != http_authority_port_kind::value) {
            return false;
        }
    } else {
        if (scheme_ == absent || path_ == absent || (has_authority && !detail::is_valid_binary_request_authority(scheme_value, authority_value))) {
            return false;
        }
        if (protocol_ != absent) {
            // RFC 9220 §3: only an extended CONNECT carries :protocol.
            if (!connect_method || !has_authority || !is_valid_http_origin_form_target(path_value, target_policy) || !detail::is_valid_extended_connect_scheme(protocol(), scheme_value)) {
                return false;
            }
        } else if (!detail::is_valid_origin_or_asterisk_form_target(known_method, path_value, target_policy)) {
            return false;
        }
    }
    // Field validation already checked Host syntax, including the empty field value.
    const auto host_value = field_value(host_);
    if (!detail::binary_request_has_required_authority(scheme_value, path_value, has_authority || !host_value.empty()) ||
        (has_authority && host_ != absent && !detail::authority_matches_host(authority_value, host_value, detail::http_uri_scheme_default_port(scheme_value)))) {
        return false;
    }
    declared_content_length_ = content_length.value();
    if ((stream_ended_ || connect_method) && declared_content_length_.value_or(0) != 0) {
        return false;
    }
    const auto synthesized_host = detail::synthesized_binary_request_host(scheme_value, {
                                                                                            .authority_ = has_authority ? std::optional(authority_value) : std::nullopt,
                                                                                            .host_ = host_ != absent ? std::optional(host_value) : std::nullopt,
                                                                                        });
    const bool has_cookie = first_cookie_ != absent;
    if (regular_.size() + static_cast<std::size_t>(synthesized_host.has_value()) + static_cast<std::size_t>(has_cookie) > max_http_header_fields) {
        return false;
    }
    return true;
}

http_request http3_request_head::build_request(borrowed_text body) const& {
    const auto cookie_value = cookie_.empty() ? field_value(first_cookie_) : std::string_view(cookie_);
    const detail::binary_request_materialization_spec spec{
        .version_ = http_protocol_version::http3,
        .target_form_ = http_request_target_form::http3,
        .method_ = method(),
        .scheme_ = scheme(),
        .authority_fields_ = {
            .authority_ = authority_ != absent ? std::optional(authority()) : std::nullopt,
            .host_ = host_ != absent ? std::optional(field_value(host_)) : std::nullopt,
        },
        .path_ = path(),
        .protocol_ = protocol(),
        .cookie_ = cookie_value,
        .body_ = body.view(),
        .regular_header_count_ = regular_.size(),
        .has_path_ = path_ != absent,
        .has_cookie_ = !cookie_value.empty(),
        .standard_connect_ = connect() && protocol_ == absent,
        .failure_message_ = "validated HTTP/3 request cannot be materialized",
    };
    return detail::materialize_binary_http_request(spec, [this](std::size_t index) noexcept {
        const auto& field = regular_[index];
        return std::pair{http_header_view{field_name(field.index_), field_value(field.index_)}, field.kind_};
    });
}

}  // namespace ruvia
