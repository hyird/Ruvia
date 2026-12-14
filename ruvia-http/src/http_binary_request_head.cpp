#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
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
    using detail::http_field_kind;
    using detail::http_request_access;
    auto request = http_request_access::make();
    const auto target = standard_connect_ ? slice(authority_) : path();
    const auto query = standard_connect_ ? std::string_view::npos : target.find('?');
    http_request_access::set_method(request, method(), known_method_);
    http_request_access::set_protocol_version(request, protocol_version_);
    http_request_access::set_target(request, target);
    http_request_access::set_scheme(request, scheme());
    http_request_access::set_authority(request, authority());
    http_request_access::set_protocol(request, protocol());
    http_request_access::set_target_form(request, protocol_version_ == http_protocol_version::http3 ? http_request_target_form::http3 : http_request_target_form::http2);
    http_request_access::set_path(request, target.substr(0, query));
    if (query != std::string_view::npos) {
        http_request_access::set_query_string(request, target.substr(query + 1));
    }
    http_request_access::set_body(request, as_bytes(body.view()));

    http_request_access::reserve_headers(request, headers_.size() + static_cast<std::size_t>(synthesize_host_) + static_cast<std::size_t>(has_cookie_));
    for (const auto& header : headers_) {
        http_request_access::add_header(request, http_header_view{slice({header.name_offset_, header.name_size_}), slice({header.value_offset_, header.value_size_})}, header.kind_);
    }
    if (synthesize_host_) {
        http_request_access::add_header(request, http_header_view{"host", slice(authority_)}, http_field_kind::host);
    }
    if (has_cookie_) {
        http_request_access::add_header(request, http_header_view{"cookie", slice(cookie_)}, http_field_kind::cookie);
    }
    return request;
}

namespace detail {

http_stream_request_head_event http_stream_request_head_access::build_outbound_push(http_stream_id stream_id, const http_request_head_view& request, http_known_method known_method, std::string_view authority) {
    http_stream_request_head_event event;
    event.stream_id_ = stream_id;
    event.protocol_version_ = http_protocol_version::http2;
    event.snapshot_.initial_end_stream_ = true;

    std::size_t total_bytes = request.method_.size() + request.scheme_.size() + authority.size() + request.target_.size();
    std::size_t regular_count = 0;
    // Every wire field was charged 32 bytes in addition to its name and
    // value, so the joined Cookie and all offsets fit the validated budget.
    std::size_t cookie_bytes = 0;
    for (const auto& header : request.headers_) {
        if (!http_ascii_equals_ignore_case(header.name(), "cookie")) {
            total_bytes += header.name().size() + header.value().size();
            ++regular_count;
        } else if (!header.value().empty()) {
            cookie_bytes += header.value().size() + (cookie_bytes == 0 ? 0U : 2U);
        }
    }
    event.storage_.reserve(total_bytes + cookie_bytes);
    event.storage_.resize(cookie_bytes);
    event.has_cookie_ = cookie_bytes != 0;
    const auto append_slice = [&event](std::string_view text) noexcept {
        const auto offset = static_cast<std::uint32_t>(event.storage_.size());
        event.storage_.append(text);
        return http_stream_request_head_event::text_slice{offset, static_cast<std::uint32_t>(text.size())};
    };

    event.method_ = append_slice(request.method_);
    event.scheme_ = append_slice(request.scheme_);
    event.authority_ = append_slice(authority);
    event.path_ = append_slice(request.target_);
    event.known_method_ = known_method;
    event.has_method_ = true;
    event.has_scheme_ = true;
    event.has_authority_ = true;
    event.has_path_ = true;

    event.headers_.reserve(regular_count);
    for (const auto& header : request.headers_) {
        const auto kind = classify_http_field(header.name());
        if (kind == http_field_kind::cookie) {
            const auto value = header.value();
            if (!value.empty()) {
                auto& used = event.cookie_.size_;
                if (used != 0) {
                    event.storage_[used++] = ';';
                    event.storage_[used++] = ' ';
                }
                std::memcpy(event.storage_.data() + used, value.data(), value.size());
                used += static_cast<std::uint32_t>(value.size());
            }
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
    event.synthesize_host_ = !event.has_host_ && !authority.empty() && binary_authority_can_supply_host(request.scheme_, authority);
    return event;
}

binary_request_head_decoder::binary_request_head_decoder(http_stream_id stream_id, http_protocol_version version, bool early_data) noexcept {
    event_.stream_id_ = stream_id;
    event_.protocol_version_ = version;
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

// RFC 9113 §8.2.3 / RFC 9114 §4.2.1. Consecutive crumbs grow the event
// directly. After an intervening field, stage only the suffix and insert it
// once at completion so alternating fields never shift the same bytes twice.
bool binary_request_head_decoder::append_cookie(std::string_view value) {
    if (value.empty()) {
        return true;
    }
    auto& cookie = event_.cookie_;
    if (!event_.has_cookie_) {
        event_.has_cookie_ = value.size() <= max_http_header_bytes && append_storage_text(value, cookie);
        return event_.has_cookie_;
    }
    constexpr std::string_view separator = "; ";
    const auto used = cookie.size_ + cookie_suffix_.size();
    if (used > max_http_header_bytes - separator.size() || value.size() > max_http_header_bytes - separator.size() - used) {
        return false;
    }
    const bool contiguous = cookie.offset_ + cookie.size_ == event_.storage_.size();
    auto& destination = contiguous ? event_.storage_ : cookie_suffix_;
    const auto added = separator.size() + value.size();
    if (contiguous && added > (std::numeric_limits<std::uint32_t>::max)() - destination.size()) {
        return false;
    }
    reserve_geometric(destination, destination.size() + added);
    destination.append(separator);
    destination.append(value);
    if (contiguous) {
        cookie.size_ += static_cast<std::uint32_t>(added);
    }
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
            event_.known_method_ = classify_http_method(value);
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
            record_pseudo(http2_request_pseudo_header::scheme);
            return true;
        }
        if (name == ":authority") {
            if (event_.has_authority_) {
                return false;
            }
            // :scheme may arrive later. Host syntax is a subset of URI
            // authority syntax; only the wider grammar needs a second parse.
            authority_is_host_ = is_valid_host_header(value);
            if ((!authority_is_host_ && !is_valid_uri_authority(value)) || !append_storage_text(value, event_.authority_)) {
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
            if (event_.has_authority_) {
                const auto authority = event_.slice(event_.authority_);
                if (value.empty() || (authority != value && !authority_matches_host(authority, value, http_uri_scheme_default_port(event_.scheme())))) {
                    return false;
                }
            }
            event_.has_host_ = true;
            break;
        case http_field_kind::cookie:
            return append_cookie(value);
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

bool binary_request_head_decoder::finalize(completion_options options) {
    if (!event_.has_method_) {
        return false;
    }
    const bool connect_method = event_.known_method_ == http_known_method::connect;
    const bool extended = event_.has_protocol_;
    const auto scheme_value = event_.slice(event_.scheme_);
    const auto path_value = event_.slice(event_.path_);
    const auto authority_value = event_.slice(event_.authority_);

    if (connect_method && !extended) {
        if (!event_.has_authority_ || event_.has_scheme_ || event_.has_path_ || !is_valid_http_connect_authority(authority_value)) {
            return false;
        }
        event_.standard_connect_ = true;
    } else {
        if (!event_.has_scheme_ || !event_.has_path_ ||
            (event_.has_authority_ && (authority_value.empty() || !authority_is_host_) && is_http_request_scheme(scheme_value)) ||
            !http_binary_request_path_matches_method_and_scheme(event_.known_method_, scheme_value, path_value)) {
            return false;
        }
        if (extended) {
            // Component syntax was checked on arrival. Extended CONNECT
            // additionally requires origin form whenever the path is nonempty.
            if (!options.enable_connect_protocol_ || !connect_method || !event_.has_authority_ ||
                (!path_value.empty() && !path_value.starts_with('/')) || !is_valid_extended_connect_scheme(event_.protocol(), scheme_value)) {
                return false;
            }
        } else if (!binary_request_has_required_authority(scheme_value, path_value, event_.has_authority_ || event_.host_.size_ != 0)) {
            return false;
        }
    }

    const auto declared_length = content_length_.value();
    if ((options.stream_ended_ || connect_method) && declared_length.value_or(0) != 0) {
        return false;
    }
    event_.synthesize_host_ = !event_.has_host_ && authority_is_host_;
    if (event_.headers_.size() + static_cast<std::size_t>(event_.synthesize_host_) + static_cast<std::size_t>(event_.has_cookie_) > max_http_header_fields) {
        return false;
    }

    if (!cookie_suffix_.empty()) {
        if (cookie_suffix_.size() > (std::numeric_limits<std::uint32_t>::max)() - event_.storage_.size()) {
            return false;
        }
        const auto insert_at = event_.cookie_.offset_ + event_.cookie_.size_;
        const auto shift = static_cast<std::uint32_t>(cookie_suffix_.size());
        event_.storage_.insert(insert_at, cookie_suffix_);
        event_.cookie_.size_ += shift;
        // Pseudo-fields precede every regular field. Host also has a cached slice.
        for (auto& header : event_.headers_) {
            if (header.name_offset_ >= insert_at) {
                header.name_offset_ += shift;
                header.value_offset_ += shift;
            }
        }
        if (event_.host_.offset_ >= insert_at) {
            event_.host_.offset_ += shift;
        }
    }

    const auto content = (options.stream_ended_ || declared_length == std::uint64_t{0} || connect_method)
        ? http_request_content_indication::no_content
        : http_request_content_indication::will_follow;
    event_.content_ = content;
    event_.snapshot_ = {
        .content_ = content,
        .declared_content_length_ = declared_length,
        .body_open_ = !options.stream_ended_ && !connect_method,
        .connect_pending_ = connect_method,
        .initial_end_stream_ = options.stream_ended_,
    };
    return true;
}

http_field_block binary_request_head_decoder::extract_push_headers() const {
    const auto cookie_value = event_.slice(event_.cookie_);
    std::size_t total_bytes = cookie_value.empty() ? 0 : std::string_view("cookie").size() + cookie_value.size();
    for (const auto& header : event_.headers_) {
        total_bytes += header.name_size_ + header.value_size_;
    }
    http_field_block block;
    block.reserve(event_.headers_.size() + static_cast<std::size_t>(!cookie_value.empty()), total_bytes);
    for (const auto& header : event_.headers_) {
        http_field_block_access::append_reserved(block,
            std::string_view(event_.storage_).substr(header.name_offset_, header.name_size_),
            std::string_view(event_.storage_).substr(header.value_offset_, header.value_size_));
    }
    if (!cookie_value.empty()) {
        http_field_block_access::append_reserved(block, "cookie", cookie_value);
    }
    return block;
}

}  // namespace detail
}  // namespace ruvia
