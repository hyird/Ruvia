#include "ruvia/http_request.h"

#include <algorithm>
#include <bitset>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_message_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/http_validated_trailers_access.h"
#include "ruvia/detail/request_cookie.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/url_encoding.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
http_request& http_request::operator=(http_request&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Publish the whole request before an old descriptor's allocator can
    // reenter. The return reference is fixed before retired storage is freed.
    auto retired = detail::http_request_access::retire_headers(*this);
    std::destroy_at(this);
    std::construct_at(this, std::move(other));
    return *this;
}

std::optional<std::string_view> http_request::header(std::string_view name) const& noexcept {
    const auto kind = detail::classify_http_field_name(name).kind_;
    const auto fields = headers();
    if (kind != detail::http_field_kind::other) {
        const auto index = headers_.first_index(detail::http_field_kind_known_slot(kind));
        if (index == fields.size()) {
            return std::nullopt;
        }
        return fields[index].value();
    }

    for (std::size_t index = 0; index < fields.size(); ++index) {
        if (headers_.kind_at(index) == detail::http_field_kind::other && http_ascii_equals_ignore_case(fields[index].name(), name)) {
            return fields[index].value();
        }
    }

    return std::nullopt;
}

http_unique_field_lookup http_request::unique_header(std::string_view name) const& noexcept {
    const auto kind = detail::classify_http_field_name(name).kind_;
    if (kind != detail::http_field_kind::other) {
        return detail::http_request_access::unique_known_header(*this, kind);
    }

    const auto fields = headers();
    http_unique_field_lookup result;
    for (std::size_t index = 0; index < fields.size() && result.status_ != unique_lookup_status::repeated; ++index) {
        if (headers_.kind_at(index) == detail::http_field_kind::other && http_ascii_equals_ignore_case(fields[index].name(), name)) {
            result.add_occurrence(fields[index].value());
        }
    }
    return result;
}

std::optional<std::string_view> http_request::last_raw_query_value(std::string_view raw_name) const& noexcept {
    std::optional<std::string_view> result;
    (void)visit_url_encoded_pairs(query_string_, [&](std::string_view name, std::string_view value) noexcept {
        if (name == raw_name) {
            result = value;
        }
        return true;
    });
    return result;
}

namespace {

template <typename visitor_type>
void visit_named_cookies(const http_request& request, std::string_view name, visitor_type&& visitor) {
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::cookie, [name, &visitor](std::string_view field) {
        while (const auto pair = detail::next_cookie_pair(field)) {
            if (pair->name() == name && !visitor(pair->value())) {
                return false;
            }
        }
        return true;
    });
}

}  // namespace

std::optional<std::string_view> http_request::cookie(std::string_view name) const& noexcept {
    std::optional<std::string_view> result;
    visit_named_cookies(*this, name, [&result](std::string_view value) noexcept {
        result = value;
        return false;
    });
    return result;
}

http_unique_field_lookup detail::unique_request_cookie(const http_request& request, std::string_view name) noexcept {
    http_unique_field_lookup result;
    visit_named_cookies(request, name, [&result](std::string_view value) noexcept {
        result.add_occurrence(value);
        return result.status_ != unique_lookup_status::repeated;
    });
    return result;
}

std::vector<http_header_view> detail::request_cookie_fields(const http_request& request) {
    std::vector<http_header_view> fields;
    (void)http_request_access::visit_known_headers(request, http_field_kind::cookie, [&request, &fields](std::string_view field) {
        if (fields.empty()) {
            const auto first = next_cookie_pair(field);
            if (!first) {
                return true;
            }
            // Size short lists exactly; only the unparsed tail contributes to the growth estimate.
            const auto second = next_cookie_pair(field);
            if (!field.empty() || http_request_access::has_repeated_known_header(request, http_field_kind::cookie)) {
                fields.reserve((std::max)(std::size_t{4}, field.size() / sizeof(http_header_view)));
            } else if (second) {
                fields.reserve(2);
            }
            fields.push_back(*first);
            if (second) {
                fields.push_back(*second);
            }
        }
        while (const auto pair = next_cookie_pair(field)) {
            fields.push_back(*pair);
        }
        return true;
    });
    return fields;
}

namespace {

// Freeze only descriptors, not the strings, before a batch can invalidate
// later slices of the same arena. Trailer validation has excluded NUL.
void append_aliased_trailers(http_header_block& retained, std::span<const http_header_view> fields, std::size_t bytes) {
    struct field_source final {
        detail::http_append_text_source name_;
        detail::http_append_text_source value_;
    };
    detail::http_header_descriptor_storage<field_source, 16> sources;
    sources.reserve(fields.size());
    for (const auto& field : fields) {
        sources.append({{field.name(), retained.storage_view()}, {field.value(), retained.storage_view()}});
    }
    detail::http_header_block_access::reserve_append(retained, fields.size(), bytes);
    for (const auto& source : sources.view()) {
        retained.append_lowercase(source.name_.prefix(retained.storage_view()), source.value_.prefix(retained.storage_view()));
    }
}

template <typename range_type>
[[nodiscard]] http_request_trailer_status append_trailer_fields(http_header_block& retained, http_field_section_budget& retained_budget, const range_type& fields) {
    detail::request_trailer_state section{retained_budget};
    std::size_t added_bytes = 0;
    bool aliases = false;
    if constexpr (std::same_as<range_type, http_header_block>) {
        aliases = &fields == &retained;
    }
    for (const auto& field : fields) {
        if (const auto status = section.charge(field.name(), field.value()); status != http_request_trailer_status::accepted) {
            return status;
        }
        added_bytes += field.name().size() + field.value().size();
        if constexpr (std::same_as<range_type, std::span<const http_header_view>>) {
            if (!aliases && !retained.empty()) {
                const auto storage = retained.storage_view();
                aliases = detail::http_text_overlaps(storage, field.name()) || detail::http_text_overlaps(storage, field.value());
            }
        }
    }

    if ((section.has_etag_ && retained.find("etag")) || !section.dictionaries_.valid(fields, retained)) {
        return http_request_trailer_status::invalid_field;
    }
    if (!aliases) {
        detail::http_header_block_access::reserve_append(retained, fields.size(), added_bytes);
        for (const auto& field : fields) {
            detail::http_header_block_access::append_lowercase_reserved(retained, field.name(), field.value());
        }
    } else if constexpr (std::same_as<range_type, http_header_block>) {
        detail::http_header_block_access::append_block(retained, fields);
    } else if constexpr (std::same_as<range_type, std::span<const http_header_view>>) {
        if (fields.size() == 1) {
            retained.append_lowercase(fields.front().name(), fields.front().value());
        } else {
            append_aliased_trailers(retained, fields, added_bytes);
        }
    }
    retained_budget = section.budget_;
    return http_request_trailer_status::accepted;
}

}  // namespace

http_request_trailer_status http_request_trailers::append(std::string_view name, std::string_view value) {
    const http_header_view field{name, value};
    return append(std::span<const http_header_view>(&field, 1));
}

http_request_trailer_status http_request_trailers::append(argument_list<http_header_view> fields) {
    return append_trailer_fields(fields_, budget_, fields.span());
}

http_request_trailer_status http_request_trailers::append(std::span<const http_header> fields) {
    return append_trailer_fields(fields_, budget_, fields);
}

http_request_trailer_status http_request_trailers::append(const http_header_block& fields) {
    return append_trailer_fields(fields_, budget_, fields);
}

http_request_trailer_status http_request_trailers::append_received(http_header_block&& fields) {
    auto budget = budget_;
    std::bitset<max_http_header_fields> discarded;
    std::size_t retained_count = 0;
    std::size_t retained_bytes = 0;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto field = fields[i];
        const auto classification = detail::parse_binary_field_name(field.name());
        if (!classification || !is_valid_http_header_value(field.value())) {
            return http_request_trailer_status::invalid_field;
        }
        if (!budget.add_field(field.name(), field.value())) {
            return http_request_trailer_status::section_too_large;
        }
        // The successful charge bounds i even when the field is discarded.
        if (detail::forbidden_request_trailer(field.name(), *classification)) {
            discarded[i] = true;
        } else {
            ++retained_count;
            retained_bytes += field.name().size() + field.value().size();
        }
    }

    if (retained_count == 0) {
        fields.clear();
    } else if (fields_.empty()) {
        if (retained_count != fields.size()) {
            fields.erase_if([&discarded, i = std::size_t{0}](http_header_view) mutable noexcept {
                return discarded[i++];
            });
        }
        fields_ = std::move(fields);
    } else {
        if (retained_count == fields.size()) {
            detail::http_header_block_access::append_block(fields_, fields);
        } else {
            detail::http_header_block_access::reserve_append(fields_, retained_count, retained_bytes);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (!discarded[i]) {
                    const auto field = fields[i];
                    detail::http_header_block_access::append_reserved(fields_, field.name(), field.value());
                }
            }
        }
        fields.clear();
    }
    budget_ = budget;
    return http_request_trailer_status::accepted;
}

std::optional<std::string_view> http_request_trailers::field(std::string_view name) const& noexcept {
    return fields_.find(name);
}

namespace {

[[nodiscard]] tl::expected<http_request, http_parse_error> make_http_request_impl(borrowed_text method, borrowed_text target, http_protocol_version protocol_version, borrowed_text explicit_scheme, borrowed_text explicit_authority, borrowed_text explicit_protocol, std::span<const http_header_view> headers, borrowed_span<std::byte> body, http_request_target_policy target_policy = http_request_target_policy::strict_rfc3986) {
    using detail::http_request_access;

    if (!detail::is_valid_http_protocol_version(protocol_version)) {
        return tl::unexpected(http_parse_error::unsupported_http_version);
    }
    const auto method_view = method.view();
    const auto target_text = target.view();
    if (!is_valid_http_method_token(method_view)) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }
    auto request = http_request_access::make();
    http_request_access::set_method(request, method_view);
    http_request_access::set_target(request, target_text);
    http_request_access::set_protocol_version(request, protocol_version);

    const bool binary_framing = protocol_version == http_protocol_version::http2 || protocol_version == http_protocol_version::http3;
    if (!explicit_protocol.empty() && (!binary_framing || request.known_method() != http_known_method::connect || !is_valid_http_header_name(explicit_protocol.view()))) {
        return tl::unexpected(http_parse_error::invalid_request_line);
    }

    http_request_target_view target_view;
    if (!explicit_protocol.empty()) {
        const auto parts = detail::parse_uri_path_query(target_text, detail::uri_path_kind::origin_form, target_policy);
        if (!parts) {
            return tl::unexpected(http_parse_error::invalid_request_target);
        }
        target_view.path_ = parts->path_;
        target_view.query_ = parts->query().value_or(std::string_view{});
    } else if (!detail::parse_request_target(request.known_method(), target_text, target_view, target_policy)) {
        return tl::unexpected(http_parse_error::invalid_request_target);
    }
    if (!explicit_scheme.empty()) {
        if (!detail::is_valid_uri_scheme(explicit_scheme.view()) || (!explicit_protocol.empty() && !detail::is_valid_extended_connect_scheme(explicit_protocol.view(), explicit_scheme.view()))) {
            return tl::unexpected(http_parse_error::invalid_request_target);
        }
        target_view.scheme_ = explicit_scheme.view();
    }
    if (!explicit_authority.empty()) {
        if (!detail::is_valid_uri_authority_for_scheme(target_view.scheme_, explicit_authority.view())) {
            return tl::unexpected(http_parse_error::invalid_host);
        }
        target_view.authority_ = explicit_authority.view();
    }
    const bool rebind_host = target_view.form_ == http_request_target_form::absolute || target_view.form_ == http_request_target_form::authority || !explicit_authority.empty();
    if (binary_framing) {
        target_view.form_ = protocol_version == http_protocol_version::http3 ? http_request_target_form::http3 : http_request_target_form::http2;
    }

    // The same recipient field rules as the wire parsers: repeated singleton
    // fields such as Range or If-Range make the request invalid instead of
    // resolving to one of their lines.
    http_field_section_budget budget;
    detail::request_field_state fields(binary_framing ? detail::request_field_framing::binary : detail::request_field_framing::http1, http_field_list_role::recipient);
    http_request_access::header_writer writer(request, (std::min)(headers.size(), max_http_header_fields));
    for (const auto& header : headers) {
        const auto& field = detail::classify_http_field_name(header.name());
        if (!field.valid_name(header.name()) || !is_valid_http_header_value(header.value())) {
            return tl::unexpected(http_parse_error::invalid_header);
        }
        if (!budget.add_field(header.name(), header.value())) {
            return tl::unexpected(http_parse_error::header_too_large);
        }
        const auto kind = field.kind_;
        if (fields.validate(field, header.value()) != detail::request_field_status::ok) {
            return tl::unexpected(kind == detail::http_field_kind::host ? http_parse_error::invalid_host : http_parse_error::invalid_header);
        }
        if (binary_framing && kind == detail::http_field_kind::host) {
            const auto authority = target_view.authority_.empty() ? std::nullopt : std::optional{target_view.authority_};
            if (!detail::valid_binary_host(protocol_version, target_view.scheme_, authority, header.value())) {
                return tl::unexpected(http_parse_error::invalid_host);
            }
        }
        writer.append(header, kind);
    }
    if (!fields.received_lists_complete()) {
        return tl::unexpected(http_parse_error::invalid_header);
    }

    http_request_access::apply_target_view(request, target_view);
    if (!explicit_protocol.empty()) {
        http_request_access::set_protocol(request, http_canonical_extended_connect_protocol(explicit_protocol));
    }
    if (rebind_host && fields.seen(detail::http_field_kind::host)) {
        auto host = target_view.authority_;
        if (!binary_framing && !target_view.scheme_.empty() && !detail::requires_http_authority(target_view.scheme_)) {
            // RFC 9112 §3.2: Host excludes userinfo even for schemes that
            // allow it in the authority. Generic URI ports need not fit Host.
            if (const auto at = host.find('@'); at != std::string_view::npos) {
                host.remove_prefix(at + 1);
            }
            if (!detail::is_valid_host_header(host)) {
                return tl::unexpected(http_parse_error::invalid_host);
            }
        }
        writer.bind_host(host);
    }
    http_request_access::set_body(request, body.view());
    return request;
}

}  // namespace

tl::expected<http_request, http_parse_error> make_http_request(borrowed_text method, borrowed_text target, argument_list<http_header_view> headers, borrowed_span<std::byte> body) {
    return make_http_request_impl(method, target, http_protocol_version::http11, {}, {}, {}, headers.span(), body);
}

tl::expected<http_request, http_parse_error> make_http_request(const http_request_options& options) {
    return make_http_request_impl(options.method_, options.target_, options.protocol_version_, options.scheme_, options.authority_, options.protocol_, options.headers_.view(), options.body_, options.request_target_policy_);
}

http_request_trailer_status detail::http_validated_trailers_access::adopt_validated(http_request_trailers& target, http_header_block&& fields, const http_field_section_budget& budget) {
    const auto initial_budget = http_trailer_section_budget();
    if (target.fields_.empty() && target.budget_.bytes() == initial_budget.bytes()) {
        if (fields.empty()) {
            fields.clear();
        } else {
            target.fields_ = std::move(fields);
        }
        target.budget_ = budget;
        return http_request_trailer_status::accepted;
    }

    auto combined = target.budget_;
    for (const auto field : fields) {
        if (!combined.add_field(field.name(), field.value())) {
            return http_request_trailer_status::section_too_large;
        }
    }
    const auto retained_line_bytes = fields.storage_bytes() + fields.size() * http_field_line_overhead;
    const std::size_t section_delta = budget.bytes() > initial_budget.bytes() ? budget.bytes() - initial_budget.bytes() : 0;
    if (section_delta > retained_line_bytes && !combined.add(section_delta - retained_line_bytes)) {
        return http_request_trailer_status::section_too_large;
    }
    if (!fields.empty()) {
        http_header_block_access::append_block(target.fields_, fields);
        fields.clear();
    }
    target.budget_ = combined;
    return http_request_trailer_status::accepted;
}

}  // namespace ruvia
