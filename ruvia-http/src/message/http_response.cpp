#include "ruvia/http_response.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "fields/http_field_kind.h"
#include "fields/http_field_validation.h"
#include "message/http_message_access.h"
#include "message/http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"

namespace ruvia {

namespace {

[[nodiscard]] std::uint64_t sequence_length_after_append(std::uint64_t current, std::uint64_t length) {
    if (length > (std::numeric_limits<std::uint64_t>::max)() - current) {
        throw std::length_error("response body sequence exceeds HTTP Content-Length");
    }
    return current + length;
}

}  // namespace

response_body_sequence::response_body_sequence(response_body_sequence&& other) noexcept :
    segments_(std::move(other.segments_)),
    size_(std::exchange(other.size_, 0)),
    has_external_(std::exchange(other.has_external_, false)) {}

response_body_sequence& response_body_sequence::operator=(response_body_sequence&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Publish both states before a retired payload or byte owner can reenter.
    response_body_sequence retired(std::move(other));
    segments_.swap(retired.segments_);
    std::swap(size_, retired.size_);
    std::swap(has_external_, retired.has_external_);
    return *this;
}

void response_body_sequence::append(outbound_bytes bytes) {
    const auto length = bytes.size();
    if (length == 0) {
        return;
    }
    const auto next_size = sequence_length_after_append(size_, length);
    segments_.emplace_back(std::move(bytes));
    size_ = next_size;
}

void response_body_sequence::append_shared(shared_bytes snapshot, std::size_t offset, std::size_t count) {
    append(shared_bytes(std::move(snapshot), offset, count));
}

void response_body_sequence::append_external(http_external_body external) {
    if (!external.payload_) {
        throw std::invalid_argument("external response body requires a payload");
    }
    const auto next_size = sequence_length_after_append(size_, external.length_);
    segments_.emplace_back(std::move(external));
    size_ = next_size;
    has_external_ = true;
}

http_response_body_segment_view response_body_sequence::segment(std::size_t index) const& {
    const auto& item = segments_.at(index);
    if (const auto* bytes = std::get_if<outbound_bytes>(&item)) {
        return http_response_body_segment_view(bytes->text(), bytes->shared());
    }
    const auto& external = std::get<http_external_body>(item);
    return http_response_body_segment_view(http_external_body_segment{external.length_, external.payload_.get()});
}

std::string_view http_response::body() const& noexcept {
    return body_.bytes();
}

std::string http_response::take_body() && {
    auto* owned = body_.extractable_bytes();
    auto bytes = owned != nullptr ? std::move(*owned).move_or_copy_text() : std::string(body_.bytes());
    body_.set_empty();
    return bytes;
}

outbound_bytes http_response::take_body_bytes() && {
    auto* owned = body_.extractable_bytes();
    auto bytes = owned != nullptr ? std::move(*owned) : outbound_bytes(body_.bytes());
    body_.set_empty();
    return bytes;
}

const shared_bytes* http_response::shared_body() const& noexcept {
    const auto* owned = body_.owned_bytes();
    return owned != nullptr ? owned->bytes_.shared() : nullptr;
}

const http_external_body* http_response::external_body() const& noexcept {
    return body_.external_body();
}

bool http_response::has_external_body() const noexcept {
    return body_.has_external();
}

bool http_response::has_sequence_body() const noexcept {
    return body_.sequence_body() != nullptr;
}

bool http_response::has_segmented_body() const noexcept {
    return body_.segmented();
}

bool http_response::has_fixed_representation() const noexcept {
    return body_.fixed_representation();
}

void http_response::mark_head_metadata_only() noexcept {
    body_.set_head_metadata_only();
}

bool http_response::has_head_metadata_only() const noexcept {
    return body_.head_metadata_only();
}

std::size_t http_response::body_segment_count() const noexcept {
    if (const auto* sequence = body_.sequence_body()) {
        return sequence->segment_count();
    }
    return body_.external_body() != nullptr || !body_.bytes().empty() ? 1 : 0;
}

http_response_body_segment_view http_response::body_segment(std::size_t index) const& {
    if (const auto* sequence = body_.sequence_body()) {
        return sequence->segment(index);
    }
    if (index >= body_segment_count()) {
        throw std::out_of_range("response body segment index is out of range");
    }
    if (const auto* external = body_.external_body()) {
        return http_response_body_segment_view(http_external_body_segment{external->length_, external->payload_.get()});
    }
    return http_response_body_segment_view(body_.bytes(), shared_body());
}

std::uint64_t http_response_body_plan::buffered_representation_length(const http_response& response) const noexcept {
    if (!status_allows_body() || content_semantics() == http_response_content_semantics::connect_tunnel) {
        return 0;
    }
    return static_cast<std::uint64_t>(detail::http_response_body_access::body(response).size());
}

bool http_buffered_response_write_plan::matches_response(const http_response& response) const noexcept {
    return response.status() == body_plan_.response_status() && content_length_ == body_plan_.buffered_representation_length(response);
}

http_buffered_response_write_plan plan_buffered_http_response_write(http_known_method request_method, const http_response& response) noexcept {
    const auto body_plan = plan_http_response_body(request_method, response.status());
    return http_buffered_response_write_plan(body_plan, body_plan.buffered_representation_length(response));
}

http_response_body_plan plan_http_response_body(http_known_method request_method, http_status_code response_status) noexcept {
    const bool body_allowed = !response_status.is_informational() && response_status != http_status::no_content && response_status != http_status::reset_content && response_status != http_status::not_modified;
    const bool auto_content_length_allowed = body_allowed || response_status == http_status::reset_content;
    const bool explicit_content_length_allowed = body_allowed || response_status == http_status::not_modified;
    const auto semantics = detail::classify_http_response_content_semantics(request_method, response_status);
    const bool connect_tunnel = semantics == http_response_content_semantics::connect_tunnel;
    return http_response_body_plan(request_method, response_status, semantics, body_allowed, !body_allowed || semantics != http_response_content_semantics::with_content, !connect_tunnel && auto_content_length_allowed, !connect_tunnel && explicit_content_length_allowed, !connect_tunnel && body_allowed);
}

http_response::http_response() noexcept = default;

http_response::http_response(http_response&& other) noexcept :
    status_code_(other.status_code_),
    headers_(std::move(other.headers_)),
    body_(std::move(other.body_)) {}

http_response& http_response::operator=(http_response&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    http_response retired(std::move(*this));
    std::destroy_at(this);
    std::construct_at(this, std::move(other));
    return *this;
}

void http_response::commit_headers(http_response_headers&& staged) noexcept {
    headers_.commit(std::move(staged));
}

http_status_code http_response::status() const noexcept {
    return status_code_;
}

http_response_headers& http_response::headers() & noexcept {
    return headers_;
}

const http_response_headers& http_response::headers() const& noexcept {
    return headers_;
}

http_response_headers http_response::take_headers() && noexcept {
    return std::move(headers_);
}

std::optional<std::string_view> http_response::header(std::string_view name) const& noexcept {
    return headers_.header(name);
}

http_unique_field_lookup http_response::unique_header(std::string_view name) const& noexcept {
    return headers_.unique_header(name);
}

void http_response::header(std::string_view key, std::string_view value, http_response_header_mode mode) {
    headers_.header(key, value, mode);
}

void http_response::content_type(http_content_type type) {
    headers_.content_type(type);
}

void http_response::allow_methods(std::uint32_t method_mask, argument_list<std::string_view> extension_methods) {
    headers_.allow_methods(method_mask, extension_methods.span());
}

void http_response::remove_header(std::string_view key) noexcept {
    headers_.remove_header(key);
}

void http_response::clear_headers() noexcept {
    headers_.clear();
}

void http_response::set_cookie(const set_cookie_plan& plan) {
    headers_.set_cookie(plan);
}

void http_response::reserve_headers(std::size_t count) {
    headers_.reserve(count);
}

void http_response::status(http_status_code status_code) {
    if (status_code == http_status::switching_protocols) {
        throw std::invalid_argument("Switching Protocols requires a dedicated protocol driver");
    }
    if (!status_code.is_final()) {
        throw std::invalid_argument("invalid final HTTP status code");
    }
    status_code_ = status_code;
}

void http_response::transfer_headers_from(const http_response& source_value, http_response_header_transfer mode) {
    headers_.transfer_from(source_value.headers_, mode);
}

void http_response::static_body(static_text value) noexcept {
    body_.set_static(value.view());
}

void http_response::fixed_representation_body(std::string&& value) noexcept {
    body_.set_owned(std::move(value), true);
}

void http_response::fixed_representation_body(std::shared_ptr<const std::string> value) {
    body_.set_owned(std::move(value), true);
}

void http_response::apply_content_encoding(std::string_view content_encoding) {
    apply_encoded_representation(content_encoding, nullptr);
}

void http_response::replace_body_with_content_encoding(std::string&& value, std::string_view content_encoding) {
    apply_encoded_representation(content_encoding, &value);
}

void http_response::apply_encoded_representation(std::string_view content_encoding, std::string* body) {
    headers_.apply_content_encoding_headers(content_encoding, body != nullptr ? std::optional<std::size_t>{body->size()} : std::nullopt);
    if (body != nullptr) {
        body_.set_owned(std::move(*body));
    } else if (!body_.has_representation()) {
        mark_head_metadata_only();
    }
}

void http_response::external_body(http_external_body body) {
    if (!body.payload_) {
        throw std::invalid_argument("external response body requires a payload");
    }
    body_.replace(std::move(body));
}

void http_response::content_range(http_content_range_spec range) {
    headers_.content_range(range);
}

void http_response::content_range_unsatisfied(http_content_length total) {
    headers_.content_range_unsatisfied(total);
}

void http_response::add_vary_token(std::string_view token) {
    headers_.add_vary_token(token);
}

// 101 is a protocol transition rather than an interim progress head. It is
// intentionally owned by a dedicated Upgrade driver instead of either generic
// response-head type.
http_interim_response_head::http_interim_response_head(http_status_code status_code, borrowed_response_headers headers) :
    status_code_(status_code),
    headers_(headers) {
    if (!status_code.is_informational() || status_code == http_status::switching_protocols) {
        throw std::invalid_argument(status_code == http_status::switching_protocols ? "Switching Protocols requires a dedicated protocol driver" : "invalid interim HTTP status code");
    }
}

bool http_interim_response_head::overlaps(std::string_view output) const noexcept {
    if (const auto fields = headers_.descriptors(); !fields.empty()) {
        return detail::http_wire_inputs_overlap(output, fields);
    }
    for (const auto field : headers()) {
        if (detail::http_text_overlaps(field.name(), output) || detail::http_text_overlaps(field.value(), output)) {
            return true;
        }
    }
    return false;
}

}  // namespace ruvia
