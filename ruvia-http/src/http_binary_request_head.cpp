#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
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
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"

namespace ruvia {

http_stream_request_head_event::http_stream_request_head_event(http_stream_request_head_event&& other) noexcept :
    storage_(std::move(other.storage_)),
    headers_(std::move(other.headers_)),
    pseudo_header_order_(other.pseudo_header_order_),
    pseudo_header_count_(std::exchange(other.pseudo_header_count_, std::uint8_t{0})),
    stream_id_(std::exchange(other.stream_id_, http_stream_id{0})),
    protocol_version_(other.protocol_version_),
    method_(std::exchange(other.method_, text_slice{})),
    scheme_(std::exchange(other.scheme_, text_slice{})),
    authority_(std::exchange(other.authority_, text_slice{})),
    host_(std::exchange(other.host_, text_slice{})),
    path_(std::exchange(other.path_, text_slice{})),
    protocol_(std::exchange(other.protocol_, text_slice{})),
    cookie_(std::exchange(other.cookie_, text_slice{})),
    snapshot_(std::exchange(other.snapshot_, http_stream_request_snapshot{})),
    expectations_(std::exchange(other.expectations_, http_request_expectations{})),
    content_(std::exchange(other.content_, http_request_content_indication::no_content)),
    has_method_(std::exchange(other.has_method_, false)),
    has_scheme_(std::exchange(other.has_scheme_, false)),
    has_authority_(std::exchange(other.has_authority_, false)),
    has_host_(std::exchange(other.has_host_, false)),
    has_path_(std::exchange(other.has_path_, false)),
    has_protocol_(std::exchange(other.has_protocol_, false)),
    known_method_(std::exchange(other.known_method_, http_known_method::unknown)),
    has_cookie_(std::exchange(other.has_cookie_, false)),
    synthesize_host_(std::exchange(other.synthesize_host_, false)),
    standard_connect_(std::exchange(other.standard_connect_, false)),
    early_data_(std::exchange(other.early_data_, false)) {}

http_stream_request_view http_stream_request_head_event::request_view() const& noexcept {
    if (!has_method_) {
        return {};
    }
    return http_stream_request_view{
        .method_ = slice(method_),
        .scheme_ = slice(scheme_),
        .path_ = slice(path_),
        .authority_ = authority(),
        .protocol_ = slice(protocol_),
        .pseudo_header_order_ = pseudo_header_order(),
    };
}

http_request http_stream_request_head_event::build_request(borrowed_text body) const& {
    if (!has_method_) {
        throw std::logic_error("multiplexed request head event is not active");
    }
    const detail::binary_request_materialization_spec spec{
        .version_ = protocol_version_,
        .target_form_ = protocol_version_ == http_protocol_version::http3 ? http_request_target_form::http3 : http_request_target_form::http2,
        .method_ = slice(method_),
        .known_method_ = known_method_,
        .scheme_ = slice(scheme_),
        .authority_fields_ = {
            .authority_ = has_authority_ ? std::optional(slice(authority_)) : std::nullopt,
            .host_ = has_host_ ? std::optional(slice(host_)) : std::nullopt,
        },
        .prevalidated_synthesized_host_ = synthesize_host_ ? std::optional(slice(authority_)) : std::nullopt,
        .path_ = slice(path_),
        .protocol_ = slice(protocol_),
        .cookie_ = has_cookie_ ? slice(cookie_) : std::string_view{},
        .body_ = body.view(),
        .regular_header_count_ = headers_.size(),
        .host_decision_precomputed_ = true,
        .has_path_ = has_path_,
        .has_cookie_ = has_cookie_,
        .standard_connect_ = standard_connect_,
        .failure_message_ = protocol_version_ == http_protocol_version::http3 ? "validated HTTP/3 request cannot be materialized" : "validated HTTP/2 request cannot be materialized",
    };
    return detail::materialize_binary_http_request(spec, [this](std::size_t index) noexcept {
        const auto& header_value = headers_[index];
        return std::pair{
            http_header_view{
                std::string_view(storage_).substr(header_value.name_offset_, header_value.name_size_),
                std::string_view(storage_).substr(header_value.value_offset_, header_value.value_size_),
            },
            header_value.kind_,
        };
    });
}

namespace detail {

http_stream_request_head_event http_stream_request_head_access::build_outbound_push(http_stream_id stream_id, const http_request_head_view& request, std::string_view authority) {
    auto event = make_empty();
    event.stream_id_ = stream_id;
    event.protocol_version_ = http_protocol_version::http2;
    event.snapshot_.initial_end_stream_ = true;

    std::size_t total_bytes = request.method_.size() + request.scheme_.size() + authority.size() + request.target_.size();
    std::size_t regular_count = 0;
    std::string cookie_joined;
    std::string_view first_cookie;
    for (const auto& header : request.headers_) {
        const auto kind = classify_http_field(header.name());
        if (kind == http_field_kind::cookie) {
            if (header.value().empty()) {
                continue;
            }
            if (first_cookie.empty() && cookie_joined.empty()) {
                first_cookie = header.value();
            } else if (!append_binary_cookie_crumb(cookie_joined, header.value(), first_cookie)) {
                throw std::length_error("HTTP/2 push request cookie is too large");
            }
        } else {
            total_bytes += header.name().size() + header.value().size();
            ++regular_count;
        }
    }
    const auto cookie_value = !cookie_joined.empty() ? std::string_view(cookie_joined) : first_cookie;
    total_bytes += cookie_value.size();
    if (total_bytes > (std::numeric_limits<std::uint32_t>::max)()) {
        throw std::length_error("HTTP/2 push request storage exceeds uint32_t range");
    }

    event.storage_.reserve(total_bytes);
    const auto append_slice = [&event](std::string_view text) noexcept {
        const auto offset = static_cast<std::uint32_t>(event.storage_.size());
        event.storage_.append(text);
        return http_stream_request_head_event::text_slice{offset, static_cast<std::uint32_t>(text.size())};
    };

    event.method_ = append_slice(request.method_);
    event.scheme_ = append_slice(request.scheme_);
    event.authority_ = append_slice(authority);
    event.path_ = append_slice(request.target_);
    event.cookie_ = append_slice(cookie_value);
    event.known_method_ = classify_http_method(request.method_);
    event.has_method_ = true;
    event.has_scheme_ = true;
    event.has_authority_ = true;
    event.has_path_ = true;
    event.has_cookie_ = !cookie_value.empty();

    event.headers_.reserve(regular_count);
    for (const auto& header : request.headers_) {
        const auto kind = classify_http_field(header.name());
        if (kind == http_field_kind::cookie) {
            continue;
        }
        const auto name_offset = static_cast<std::uint32_t>(event.storage_.size());
        event.storage_.resize(name_offset + header.name().size());
        for (std::size_t i = 0; i < header.name().size(); ++i) {
            event.storage_[name_offset + i] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(header.name()[i])));
        }
        const auto value_slice = append_slice(header.value());
        if (kind == http_field_kind::host) {
            event.has_host_ = true;
            event.host_ = value_slice;
        }
        event.headers_.push_back({
            .name_offset_ = name_offset,
            .name_size_ = static_cast<std::uint32_t>(header.name().size()),
            .value_offset_ = value_slice.offset_,
            .value_size_ = value_slice.size_,
            .kind_ = kind,
        });
    }
    event.synthesize_host_ = !event.has_host_ && !authority.empty() && (is_http_request_scheme(request.scheme_) || is_valid_host_header(authority));
    return event;
}

binary_request_head_decoder::binary_request_head_decoder(http_stream_id stream_id, http_protocol_version version, bool stream_ended, bool early_data, bool validate_connect_host_syntax) noexcept :
    validate_connect_host_syntax_(validate_connect_host_syntax) {
    event_.stream_id_ = stream_id;
    event_.protocol_version_ = version;
    event_.snapshot_.initial_end_stream_ = stream_ended;
    event_.early_data_ = early_data;
}

bool binary_request_head_decoder::append_storage_text(std::string_view text, http_stream_request_head_event::text_slice& slice) {
    constexpr auto max_u32 = static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)());
    if (text.size() > max_u32 - event_.storage_.size()) {
        return false;
    }
    reserve_geometric(event_.storage_, event_.storage_.size() + text.size());
    const auto offset = static_cast<std::uint32_t>(event_.storage_.size());
    event_.storage_.append(text);
    slice = {.offset_ = offset, .size_ = static_cast<std::uint32_t>(text.size())};
    return true;
}

bool binary_request_head_decoder::accept_header(std::string_view name, std::string_view value, http_request_target_policy target_policy) {
    if (name.empty()) {
        return false;
    }
    const auto record_pseudo = [&](http2_request_pseudo_header pseudo) noexcept {
        if (event_.protocol_version_ == http_protocol_version::http2) {
            assert(event_.pseudo_header_count_ < event_.pseudo_header_order_.size());
            event_.pseudo_header_order_[event_.pseudo_header_count_++] = pseudo;
        }
    };

    if (name.front() == ':') {
        if (regular_seen_) {
            return false;
        }
        if (name == ":method") {
            if (event_.has_method_ || !is_valid_http_method_token(value) || !append_storage_text(value, event_.method_)) {
                return false;
            }
            event_.has_method_ = true;
            known_method_ = classify_http_method(value);
            event_.known_method_ = known_method_;
            record_pseudo(http2_request_pseudo_header::method);
            return true;
        }
        if (name == ":protocol") {
            if (event_.has_protocol_ || !is_valid_http_header_name(value) || !append_storage_text(value, event_.protocol_)) {
                return false;
            }
            event_.has_protocol_ = true;
            record_pseudo(http2_request_pseudo_header::protocol);
            return true;
        }
        if (name == ":scheme") {
            if (event_.has_scheme_ || !is_valid_uri_scheme(value) || !append_storage_text(value, event_.scheme_)) {
                return false;
            }
            event_.has_scheme_ = true;
            scheme_default_port_ = http_uri_scheme_default_port(value);
            record_pseudo(http2_request_pseudo_header::scheme);
            return true;
        }
        if (name == ":authority") {
            if (event_.has_authority_ || !is_valid_uri_authority(value) || !append_storage_text(value, event_.authority_)) {
                return false;
            }
            event_.has_authority_ = true;
            record_pseudo(http2_request_pseudo_header::authority);
            return true;
        }
        if (name == ":path") {
            if (event_.has_path_ || (!value.empty() && value != "*" && !is_valid_binary_request_path_components(value, target_policy)) || !append_storage_text(value, event_.path_)) {
                return false;
            }
            event_.has_path_ = true;
            record_pseudo(http2_request_pseudo_header::path);
            return true;
        }
        return false;
    }

    if (!is_valid_binary_field_name(name) || !is_valid_http_header_value(value) || is_forbidden_http_binary_connection_field(name)) {
        return false;
    }
    regular_seen_ = true;
    const auto kind = classify_http_field(name);
    if (validate_request_field(kind, value, http_field_list_role::recipient, request_fields_) != request_field_status::ok) {
        return false;
    }
    switch (kind) {
        case http_field_kind::host:
            if (event_.has_authority_ && !authority_matches_host(event_.slice(event_.authority_), value, scheme_default_port_)) {
                return false;
            }
            event_.has_host_ = true;
            break;
        case http_field_kind::cookie:
            if (value.empty()) {
                return true;
            }
            if (first_cookie_.size_ == 0 && joined_cookie_.empty()) {
                if (value.size() > max_http_header_bytes) {
                    return false;
                }
                return append_storage_text(value, first_cookie_);
            }
            return append_binary_cookie_crumb(joined_cookie_, value, event_.slice(first_cookie_));
        case http_field_kind::expect:
            event_.expectations_.update(value);
            break;
        case http_field_kind::content_length:
            if (content_length_.parse_field(value) != http_content_length_parse_status::ok) {
                return false;
            }
            break;
        case http_field_kind::other:
            if (name == "priority") {
                saw_priority_field_ = true;
            }
            break;
        default:
            break;
    }

    if (event_.headers_.size() >= max_http_header_fields) {
        return false;
    }
    constexpr auto max_u32 = static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)());
    if (name.size() > max_u32 - event_.storage_.size() || value.size() > max_u32 - event_.storage_.size() - name.size()) {
        return false;
    }
    if (event_.headers_.empty()) {
        event_.headers_.reserve(16);
    }
    reserve_geometric(event_.storage_, event_.storage_.size() + name.size() + value.size());
    const auto name_offset = static_cast<std::uint32_t>(event_.storage_.size());
    event_.storage_.append(name);
    const auto value_offset = static_cast<std::uint32_t>(event_.storage_.size());
    event_.storage_.append(value);
    if (kind == http_field_kind::host) {
        event_.host_ = {.offset_ = value_offset, .size_ = static_cast<std::uint32_t>(value.size())};
    }
    reserve_geometric(event_.headers_, event_.headers_.size() + 1);
    event_.headers_.push_back({
        .name_offset_ = name_offset,
        .name_size_ = static_cast<std::uint32_t>(name.size()),
        .value_offset_ = value_offset,
        .value_size_ = static_cast<std::uint32_t>(value.size()),
        .kind_ = kind,
    });
    return true;
}

bool binary_request_head_decoder::finalize(const completion_options& options, http_request_target_policy target_policy) {
    if (options.stream_ended_.has_value()) {
        event_.snapshot_.initial_end_stream_ = *options.stream_ended_;
    }
    if (!event_.has_method_) {
        return false;
    }
    const bool connect_method = known_method_ == http_known_method::connect;
    const bool extended = event_.has_protocol_;
    const auto scheme_value = event_.slice(event_.scheme_);
    const auto path_value = event_.slice(event_.path_);
    const auto authority_value = event_.slice(event_.authority_);

    if (connect_method && !extended) {
        if (!event_.has_authority_ || event_.has_scheme_ || event_.has_path_ || !is_valid_http_connect_authority(authority_value)) {
            return false;
        }
        if (validate_connect_host_syntax_) {
            const auto parsed = parse_http_authority(authority_value);
            if (!parsed || parsed->port_kind() != http_authority_port_kind::value) {
                return false;
            }
        }
        event_.standard_connect_ = true;
    } else {
        if (!event_.has_scheme_ || !event_.has_path_ ||
            (event_.has_authority_ && !is_valid_binary_request_authority(scheme_value, authority_value))) {
            return false;
        }
        if (extended) {
            if (!options.enable_connect_protocol_ || !options.peer_settings_known_ || !connect_method || !event_.has_authority_ ||
                !http_binary_is_valid_extended_connect_path(scheme_value, path_value, target_policy) ||
                !is_valid_extended_connect_scheme(event_.slice(event_.protocol_), scheme_value)) {
                return false;
            }
        } else {
            const bool has_authority_or_host = event_.has_authority_ || (event_.has_host_ && event_.host_.size_ != 0);
            if (!http_binary_request_path_matches_method_and_scheme(known_method_, scheme_value, path_value) ||
                !binary_request_has_required_authority(scheme_value, path_value, has_authority_or_host)) {
                return false;
            }
        }
    }

    if (event_.has_authority_ && event_.has_host_ && !authority_matches_host(authority_value, event_.slice(event_.host_), scheme_default_port_)) {
        return false;
    }

    const auto declared_length = content_length_.value();
    if ((event_.stream_ended() || connect_method) && declared_length.value_or(0) != 0) {
        return false;
    }

    if (!joined_cookie_.empty()) {
        if (!append_storage_text(joined_cookie_, event_.cookie_)) {
            return false;
        }
        joined_cookie_.clear();
        event_.has_cookie_ = true;
    } else if (first_cookie_.size_ != 0) {
        event_.cookie_ = first_cookie_;
        event_.has_cookie_ = true;
    }

    // append_storage_text may grow storage_ and invalidate prior string_views into it.
    // For http(s), is_valid_binary_request_authority already verified Host syntax.
    const auto post_scheme = event_.slice(event_.scheme_);
    const auto post_authority = event_.slice(event_.authority_);
    event_.synthesize_host_ = !event_.has_host_ && event_.has_authority_ && (is_http_request_scheme(post_scheme) || is_valid_host_header(post_authority));
    if (event_.headers_.size() + static_cast<std::size_t>(event_.synthesize_host_) + static_cast<std::size_t>(event_.has_cookie_) > max_http_header_fields) {
        return false;
    }

    const auto content = (event_.stream_ended() || declared_length == std::uint64_t{0} || connect_method)
        ? http_request_content_indication::no_content
        : http_request_content_indication::will_follow;
    event_.content_ = content;
    event_.snapshot_ = {
        .content_ = content,
        .declared_content_length_ = declared_length,
        .priority_update_ = options.priority_update_,
        .body_open_ = options.override_body_open_.value_or(!event_.stream_ended() && !connect_method),
        .connect_pending_ = connect_method,
        .initial_end_stream_ = event_.stream_ended(),
    };
    return true;
}

http_field_block binary_request_head_decoder::extract_push_headers() const {
    const auto cookie_value = event_.has_cookie_ ? event_.slice(event_.cookie_) : (!joined_cookie_.empty() ? std::string_view(joined_cookie_) : event_.slice(first_cookie_));
    std::size_t total_bytes = cookie_value.empty() ? 0 : std::string_view("cookie").size() + cookie_value.size();
    for (const auto& header : event_.headers_) {
        total_bytes += header.name_size_ + header.value_size_;
    }
    http_field_block block;
    block.reserve(event_.headers_.size() + static_cast<std::size_t>(!cookie_value.empty()), total_bytes);
    for (const auto& header : event_.headers_) {
        block.append(
            std::string_view(event_.storage_).substr(header.name_offset_, header.name_size_),
            std::string_view(event_.storage_).substr(header.value_offset_, header.value_size_));
    }
    if (!cookie_value.empty()) {
        block.append("cookie", cookie_value);
    }
    return block;
}

}  // namespace detail
}  // namespace ruvia
