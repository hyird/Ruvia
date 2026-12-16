#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_content_plan.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "websocket_negotiation.h"

namespace ruvia {
namespace {

// Private in-memory records, never sent on the wire. A field name is
// nonempty, so zero can introduce two full-width, unaligned lengths.
constexpr std::size_t short_record = 3;
constexpr std::size_t wide_record = 2 + 2 * sizeof(std::uint32_t);
static_assert(max_http_header_fields * wide_record <= UINT16_MAX);
constexpr auto max_text_bytes = (std::min)(std::size_t{UINT32_MAX}, SIZE_MAX - max_http_header_fields * wide_record);

[[nodiscard]] constexpr std::size_t field_record_size(std::size_t name, std::size_t value) noexcept {
    return name <= UINT8_MAX && value <= UINT8_MAX ? short_record : wide_record;
}

}  // namespace

http_stream_request_head_event::http_stream_request_head_event(http_stream_request_head_event&& other) noexcept :
    overflow_(std::move(other.overflow_)),
    capacity_(std::exchange(other.capacity_, other.local_.size())),
    text_size_(std::exchange(other.text_size_, 0)),
    directory_size_(std::exchange(other.directory_size_, 0)),
    header_count_(std::exchange(other.header_count_, 0)),
    stream_id_(std::exchange(other.stream_id_, http_stream_id{0})),
    method_(std::exchange(other.method_, text_slice{})),
    scheme_(std::exchange(other.scheme_, text_slice{})),
    authority_(std::exchange(other.authority_, text_slice{})),
    host_(std::exchange(other.host_, text_slice{})),
    path_(std::exchange(other.path_, text_slice{})),
    protocol_(std::exchange(other.protocol_, text_slice{})),
    cookie_(std::exchange(other.cookie_, text_slice{})),
    pseudo_header_order_(other.pseudo_header_order_),
    pseudo_header_count_(std::exchange(other.pseudo_header_count_, std::uint8_t{0})),
    protocol_version_(other.protocol_version_),
    snapshot_(std::exchange(other.snapshot_, http_stream_request_snapshot{})),
    expectations_(std::exchange(other.expectations_, http_request_expectations{})),
    has_authority_(std::exchange(other.has_authority_, false)),
    has_host_(std::exchange(other.has_host_, false)),
    known_method_(std::exchange(other.known_method_, http_known_method::unknown)),
    synthesize_host_(std::exchange(other.synthesize_host_, false)),
    early_data_(std::exchange(other.early_data_, false)) {
    if (!overflow_) {
        std::memcpy(local_.data(), other.local_.data(), local_.size());
    }
}

void http_stream_request_head_event::grow(std::size_t capacity) {
    auto next = std::make_unique_for_overwrite<char[]>(capacity);
    const auto* current = bytes();
    std::memcpy(next.get(), current, text_size_);
    if (directory_size_ != 0) {
        std::memcpy(next.get() + capacity - directory_size_, current + capacity_ - directory_size_, directory_size_);
    }
    overflow_.swap(next);
    capacity_ = capacity;
}

void http_stream_request_head_event::reserve_append(std::size_t additional) {
    const auto required = text_size_ + additional + directory_size_;
    if (required > capacity_) {
        // A large first field should not force a second copy as soon as
        // one more small field arrives.
        constexpr std::size_t headroom = 128;
        grow((std::max)(saturating_add(required, headroom), saturating_add(capacity_, capacity_)));
    }
}

http_stream_request_head_event::text_slice http_stream_request_head_event::append_text(std::string_view text) {
    reserve_append(text.size());
    const text_slice result{text_size_, static_cast<std::uint32_t>(text.size())};
    if (!text.empty()) {
        std::memcpy(bytes() + text_size_, text.data(), text.size());
        text_size_ += result.size_;
    }
    return result;
}

// Both producers bound the text before narrowing. Keep classification next
// to the lengths so materialization never has to look up a name again.
void http_stream_request_head_event::append_header(std::string_view name, std::string_view value, detail::http_field_kind kind) {
    const auto width = field_record_size(name.size(), value.size());
    reserve_append(name.size() + value.size() + width);
    auto* const storage = bytes();
    auto* const record = storage + capacity_ - directory_size_;
    record[-1] = static_cast<char>(kind);
    if (width == short_record) {
        record[-2] = static_cast<char>(name.size());
        record[-3] = static_cast<char>(value.size());
    } else {
        record[-2] = 0;
        const std::array lengths{static_cast<std::uint32_t>(name.size()), static_cast<std::uint32_t>(value.size())};
        std::memcpy(record - wide_record, lengths.data(), wide_record - 2);
    }
    std::memcpy(storage + text_size_, name.data(), name.size());
    const auto value_offset = text_size_ + name.size();
    if (!value.empty()) {
        std::memcpy(storage + value_offset, value.data(), value.size());
    }
    if (kind == detail::http_field_kind::host) {
        has_host_ = true;
        host_ = {static_cast<std::uint32_t>(value_offset), static_cast<std::uint32_t>(value.size())};
    }
    text_size_ = static_cast<std::uint32_t>(value_offset + value.size());
    directory_size_ += static_cast<std::uint16_t>(width);
    ++header_count_;
}

std::size_t http_stream_request_head_event::regular_fields_offset() const noexcept {
    // Pseudo-fields occupy the prefix in wire order, with no stored names.
    return method_.size_ + scheme_.size_ + authority_.size_ + path_.size_ + protocol_.size_;
}

template <typename visitor_type>
void http_stream_request_head_event::visit_headers(const visitor_type& visit) const {
    const auto* const storage = bytes();
    const auto* record = storage + capacity_;
    auto offset = regular_fields_offset();
    for (std::size_t i = 0; i < header_count_; ++i) {
        const auto kind = static_cast<detail::http_field_kind>(record[-1]);
        std::size_t name_size = static_cast<unsigned char>(record[-2]);
        std::size_t value_size = static_cast<unsigned char>(record[-3]);
        if (name_size == 0) {
            record -= wide_record;
            std::array<std::uint32_t, 2> lengths;
            std::memcpy(lengths.data(), record, wide_record - 2);
            name_size = lengths[0];
            value_size = lengths[1];
        } else {
            record -= short_record;
        }
        if (offset == cookie_.offset_) {
            offset += cookie_.size_;
        }
        const auto* name = storage + offset;
        visit(http_header_view{std::string_view(name, name_size), std::string_view(name + name_size, value_size)}, kind);
        offset += name_size + value_size;
    }
}

http_stream_request_view http_stream_request_head_event::request_view() const& noexcept {
    if (method_.size_ == 0) {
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
    if (method_.size_ == 0) {
        throw std::logic_error("multiplexed request head event is not active");
    }
    using detail::http_field_kind;
    using detail::http_request_access;
    auto request = http_request_access::make();
    const bool standard_connect = connect() && protocol_.size_ == 0;
    const auto target = standard_connect ? slice(authority_) : path();
    const auto query = standard_connect ? std::string_view::npos : target.find('?');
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

    http_request_access::header_writer writer(request, header_count_ + static_cast<std::size_t>(synthesize_host_) + static_cast<std::size_t>(cookie_.size_ != 0));
    visit_headers([&writer](http_header_view field, http_field_kind kind) noexcept {
        writer.append(field, kind);
    });
    if (synthesize_host_) {
        writer.append(http_header_view{"host", slice(authority_)}, http_field_kind::host);
    }
    if (cookie_.size_ != 0) {
        writer.append(http_header_view{"cookie", slice(cookie_)}, http_field_kind::cookie);
    }
    return request;
}

namespace detail {

http_submit_status binary_request_plan::prepare(std::uint64_t limit, http_request_target_policy target_policy, http_submit_status extended_connect) noexcept {
    constexpr auto invalid = http_submit_status::invalid_message;
    const auto method = request_.method_.view();
    const auto scheme = request_.scheme_.view();
    const auto path = request_.target_.view();
    binary_field_section_size budget(limit);
    auto content = http_request_content_indication::no_content;
    if (method_ == http_known_method::connect) {
        // CONNECT DATA belongs to the tunnel, not to a request body.
        if (!request_.content_.without_content() || request_.expectation_ != http_client_request_expectation::none) {
            return invalid;
        }
        ends_with_head_ = false;
        if (!authority_) {
            authority_.emplace();
        }
        if (!request_.protocol_) {
            if (!is_valid_http_connect_authority(*authority_) || !budget.add(":method", method) || !budget.add(":authority", *authority_)) {
                return invalid;
            }
            return prepare_fields(budget, content) ? http_submit_status::accepted : invalid;
        }
        if (extended_connect != http_submit_status::accepted) {
            return extended_connect;
        }
        protocol_ = http_canonical_extended_connect_protocol(*request_.protocol_);
        if (!is_valid_http_header_name(*request_.protocol_) || (protocol_ == "websocket" && !is_http_request_scheme(scheme)) || !budget.add(":protocol", protocol_)) {
            return invalid;
        }
    } else {
        // Protocol upgrades other than extended CONNECT belong to HTTP/1.
        if (request_.protocol_ || (method_ == http_known_method::unknown && !is_valid_http_method_token(method))) {
            return invalid;
        }
        if (const auto length = request_.content_.declared_length()) {
            declared_length_ = length->value();
            if (method != "TRACE") {
                length_size_ = format_decimal(length_, *declared_length_).size();
            }
        }
        // A streaming zero permits trailers, but not DATA or 100-continue.
        ends_with_head_ = !request_.content_.streaming_content() && declared_length_.value_or(0) == 0;
        if (declared_length_ ? *declared_length_ != 0 : !ends_with_head_) {
            content = http_request_content_indication::will_follow;
        }
        if (!is_valid_http_client_expectation(request_.expectation_, content) || (request_.expectation_ == http_client_request_expectation::continue_ && !budget.add("expect", http_continue_expectation_token)) || (length_size_ != 0 && !budget.add("content-length", content_length()))) {
            return invalid;
        }
    }

    // RFC 9113 §8.3.1 / RFC 9114 §4.3.1: asterisk-form omits :authority.
    if (!is_valid_uri_scheme(scheme) || !binary_request_has_required_authority(scheme, path, authority_.has_value()) || (authority_ && (path == "*" || !is_valid_binary_request_authority(scheme, *authority_))) ||
        !http_binary_request_path_matches_method_and_scheme(method_, scheme, path) || (!path.empty() && path != "*" && !is_valid_http_origin_form_target(path, target_policy))) {
        return invalid;
    }
    if (!budget.add(":method", method) || !budget.add(":scheme", scheme) || (authority_ && !budget.add(":authority", *authority_)) || !budget.add(":path", path)) {
        return invalid;
    }
    return prepare_fields(budget, content) ? http_submit_status::accepted : invalid;
}

bool binary_request_plan::prepare_push(http_request_target_policy target_policy) noexcept {
    // RFC 9113 §8.4: promises carry :authority, even when the scheme
    // permits an empty authority, and never carry request content.
    if ((method_ != http_known_method::get && method_ != http_known_method::head) || request_.protocol_ || !request_.content_.without_content()) {
        return false;
    }
    if (!authority_) {
        authority_.emplace();
    }
    return prepare(max_http_header_bytes, target_policy, http_submit_status::accepted) == http_submit_status::accepted;
}

bool binary_request_plan::prepare_fields(binary_field_section_size& budget, http_request_content_indication content) noexcept {
    const auto source = request_.field_source_;
    if (!is_valid_http_request_field_source(source)) {
        return false;
    }
    const bool connect = method_ == http_known_method::connect;
    const bool allow_host = !connect || (!protocol_.empty() && protocol_ != "websocket");
    const auto scheme = connect && protocol_.empty() ? std::string_view{} : request_.scheme_.view();
    std::optional<websocket_request_header_validator> websocket;
    if (protocol_ == "websocket") {
        websocket.emplace(http_field_list_role::sender);
    }
    request_field_state fields{request_field_framing::binary, http_field_list_role::sender, source};
    std::size_t materialized = static_cast<std::size_t>(request_.expectation_ == http_client_request_expectation::continue_) + static_cast<std::size_t>(length_size_ != 0);
    bool has_cookie = false;
    const auto accept = [&](std::string_view name, std::string_view value) noexcept {
        if (!budget.add(name, value)) {
            return false;
        }
        const auto& field = classify_http_field_name(name);
        if (field.connection_specific() || !field.valid_name(name) || !is_valid_http_header_value(value)) {
            return false;
        }
        const auto kind = field.kind_;
        // CONNECT has no request trailers, but TE describes the response.
        if ((connect && kind == http_field_kind::trailer) || (!allow_host && kind == http_field_kind::host) || fields.validate(kind, value) != request_field_status::ok) {
            return false;
        }
        if (kind == http_field_kind::host && authority_ && !authority_matches_host(*authority_, value, http_uri_scheme_default_port(scheme))) {
            return false;
        }
        if (websocket && (kind == http_field_kind::sec_websocket_key || (kind == http_field_kind::other && http_ascii_equals_ignore_case(name, "sec-websocket-accept")) || !websocket->observe_header(kind, value))) {
            return false;
        }
        if (kind == http_field_kind::cookie) {
            has_cookie = has_cookie || !value.empty();
        } else if (++materialized > max_http_header_fields) {
            return false;
        }
        names_.record(field);
        return true;
    };
    for (const auto& field : offer_) {
        if (!accept(field.name(), field.value())) {
            return false;
        }
    }
    for (const auto& field : request_.headers_) {
        if (!accept(field.name(), field.value())) {
            return false;
        }
    }
    // The byte budget charges every crumb; the decoded field count charges
    // one joined Cookie and a synthesized Host when needed.
    materialized += static_cast<std::size_t>(has_cookie);
    if (materialized > max_http_header_fields || (materialized == max_http_header_fields && !fields.seen(http_field_kind::host) && authority_ && binary_authority_can_supply_host(scheme, *authority_)) || (websocket && !websocket->client_offers_valid())) {
        return false;
    }
    if (content == http_request_content_indication::no_content) {
        return true;
    }
    const auto semantics = classify_http_request_content_semantics(request_.method_);
    return semantics != http_request_content_semantics::forbidden && (source == http_request_field_source::forwarded || semantics != http_request_content_semantics::content_type_required || fields.seen(http_field_kind::content_type));
}

http_stream_request_head_event http_stream_request_head_access::build_outbound_push(http_stream_id stream_id, const binary_request_plan& plan) {
    const auto& request = plan.request_;
    const auto authority = *plan.authority_;
    http_stream_request_head_event event;
    event.stream_id_ = stream_id;
    event.protocol_version_ = http_protocol_version::http2;
    event.snapshot_.initial_end_stream_ = true;

    std::size_t total_bytes = request.method_.size() + request.scheme_.size() + authority.size() + request.target_.size();
    // Every wire field was charged 32 bytes in addition to its name and
    // value, so the directory and joined Cookie fit the validated budget.
    std::size_t cookie_bytes = 0;
    std::size_t index = 0;
    for (const auto& header : request.headers_) {
        if (plan.names_.at(index++, header.name()).kind_ != http_field_kind::cookie) {
            total_bytes += field_record_size(header.name().size(), header.value().size()) + header.name().size() + header.value().size();
        } else if (!header.value().empty()) {
            cookie_bytes += header.value().size() + (cookie_bytes == 0 ? 0U : 2U);
        }
    }
    if (total_bytes + cookie_bytes > event.capacity_) {
        event.grow(total_bytes + cookie_bytes);
    }
    event.method_ = event.append_text(request.method_);
    event.scheme_ = event.append_text(request.scheme_);
    event.authority_ = event.append_text(authority);
    event.path_ = event.append_text(request.target_);
    event.known_method_ = plan.method_;
    event.has_authority_ = true;

    event.cookie_.offset_ = event.text_size_;
    event.text_size_ += static_cast<std::uint32_t>(cookie_bytes);
    index = 0;
    for (const auto& header : request.headers_) {
        const auto& field = plan.names_.at(index++, header.name());
        const auto kind = field.kind_;
        if (kind == http_field_kind::cookie) {
            const auto value = header.value();
            if (!value.empty()) {
                auto* cookie = event.bytes() + event.cookie_.offset_;
                auto& used = event.cookie_.size_;
                if (used != 0) {
                    cookie[used++] = ';';
                    cookie[used++] = ' ';
                }
                std::memcpy(cookie + used, value.data(), value.size());
                used += static_cast<std::uint32_t>(value.size());
            }
            continue;
        }
        if (field.name_.empty()) {
            const auto name_offset = event.text_size_;
            event.append_header(header.name(), header.value(), kind);
            http_ascii_lowercase_in_place(event.bytes() + name_offset, header.name().size());
        } else {
            event.append_header(field.name_, header.value(), kind);
        }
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
    if (text.size() > max_text_bytes - event_.text_size_) {
        return false;
    }
    slice = event_.append_text(text);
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
    if (cookie.size_ == 0) {
        return value.size() <= max_http_header_bytes && append_storage_text(value, cookie);
    }
    constexpr std::string_view separator = "; ";
    const auto used = cookie.size_ + cookie_suffix_.size();
    if (used > max_http_header_bytes - separator.size() || value.size() > max_http_header_bytes - separator.size() - used) {
        return false;
    }
    const auto added = separator.size() + value.size();
    if (cookie.offset_ + cookie.size_ == event_.text_size_) {
        if (added > max_text_bytes - event_.text_size_) {
            return false;
        }
        event_.reserve_append(added);
        auto* out = event_.bytes() + event_.text_size_;
        std::memcpy(out, separator.data(), separator.size());
        std::memcpy(out + separator.size(), value.data(), value.size());
        event_.text_size_ += static_cast<std::uint32_t>(added);
        cookie.size_ += static_cast<std::uint32_t>(added);
    } else {
        reserve_geometric(cookie_suffix_, cookie_suffix_.size() + added);
        cookie_suffix_.append(separator);
        cookie_suffix_.append(value);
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
            if (event_.method_.size_ != 0 || !is_valid_http_method_token(value) || !append_storage_text(value, event_.method_)) {
                return false;
            }
            event_.known_method_ = classify_http_method(value);
            record_pseudo(http2_request_pseudo_header::method);
            return true;
        }
        if (name == ":protocol") {
            if (event_.protocol_.size_ != 0 || !is_valid_http_header_name(value) || !append_storage_text(value, event_.protocol_)) {
                return false;
            }
            record_pseudo(http2_request_pseudo_header::protocol);
            return true;
        }
        if (name == ":scheme") {
            if (event_.scheme_.size_ != 0 || !is_valid_uri_scheme(value) || !append_storage_text(value, event_.scheme_)) {
                return false;
            }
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
            if (has_path_ || (!value.empty() && value != "*" && !is_valid_binary_request_path_components(value, target_policy)) || !append_storage_text(value, event_.path_)) {
                return false;
            }
            has_path_ = true;
            record_pseudo(http2_request_pseudo_header::path);
            return true;
        }
        return false;
    }

    const auto field = parse_binary_field_name(name);
    if (!field || field->connection_specific() || !is_valid_http_header_value(value)) {
        return false;
    }
    regular_seen_ = true;
    const auto kind = field->kind_;
    if (request_fields_.validate(kind, value) != request_field_status::ok) {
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
        default:
            break;
    }

    const auto remaining = max_text_bytes - event_.text_size_;
    if (event_.header_count_ >= max_http_header_fields || name.size() > remaining || value.size() > remaining - name.size()) {
        return false;
    }
    event_.append_header(name, value, kind);
    return true;
}

bool binary_request_head_decoder::finalize(completion_options options) {
    if (event_.method_.size_ == 0) {
        return false;
    }
    const bool connect_method = event_.connect();
    const bool extended = event_.protocol_.size_ != 0;
    const auto scheme_value = event_.slice(event_.scheme_);
    const auto path_value = event_.slice(event_.path_);
    const auto authority_value = event_.slice(event_.authority_);

    if (connect_method && !extended) {
        if (!event_.has_authority_ || !scheme_value.empty() || has_path_ || !is_valid_http_connect_authority(authority_value)) {
            return false;
        }
    } else {
        if (scheme_value.empty() || !has_path_ ||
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
    if (event_.header_count_ + static_cast<std::size_t>(event_.synthesize_host_) + static_cast<std::size_t>(event_.cookie_.size_ != 0) > max_http_header_fields) {
        return false;
    }

    if (!cookie_suffix_.empty()) {
        if (cookie_suffix_.size() > max_text_bytes - event_.text_size_) {
            return false;
        }
        const auto insert_at = event_.cookie_.offset_ + event_.cookie_.size_;
        const auto shift = static_cast<std::uint32_t>(cookie_suffix_.size());
        event_.reserve_append(shift);
        auto* out = event_.bytes() + insert_at;
        std::memmove(out + shift, out, event_.text_size_ - insert_at);
        std::memcpy(out, cookie_suffix_.data(), shift);
        event_.text_size_ += shift;
        event_.cookie_.size_ += shift;
        // Only Host has an absolute slice in the regular field region.
        if (event_.host_.offset_ >= insert_at) {
            event_.host_.offset_ += shift;
        }
    }

    const auto content = (options.stream_ended_ || declared_length == std::uint64_t{0} || connect_method)
        ? http_request_content_indication::no_content
        : http_request_content_indication::will_follow;
    event_.snapshot_ = {
        .content_ = content,
        .declared_content_length_ = declared_length,
        .body_open_ = !options.stream_ended_ && !connect_method,
        .connect_pending_ = connect_method,
        .initial_end_stream_ = options.stream_ended_,
    };
    return true;
}

http_header_block binary_request_head_decoder::extract_push_headers() const {
    const auto cookie_value = event_.slice(event_.cookie_);
    const auto total_bytes = event_.text_size_ - event_.regular_fields_offset() + (cookie_value.empty() ? 0 : std::string_view("cookie").size());
    http_header_block block;
    block.reserve(event_.header_count_ + static_cast<std::size_t>(!cookie_value.empty()), total_bytes);
    event_.visit_headers([&block](http_header_view field, http_field_kind) {
        http_header_block_access::append_reserved(block, field.name(), field.value());
    });
    if (!cookie_value.empty()) {
        http_header_block_access::append_reserved(block, "cookie", cookie_value);
    }
    return block;
}

}  // namespace detail
}  // namespace ruvia
