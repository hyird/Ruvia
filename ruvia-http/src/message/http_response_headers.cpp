#include "ruvia/http_response_headers.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "fields/http_content_range_wire.h"
#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "message/http_response_framing.h"
#include "message/http_wire_writer.h"
#include "multipart/http_multipart_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/http_digest_fields.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace ruvia::detail {

namespace {

template <std::size_t n>
[[nodiscard]] consteval http_response_header static_response_header(std::string_view name, const char (&bytes_value)[n], std::uint32_t known_bit) {
    static_assert(n > 1 && response_header_storage_size_fits(0, n - 1));
    if (name.empty() || name.size() > n - 1 || bytes_value[n - 1] != '\0' || !std::string_view(bytes_value, n - 1).starts_with(name)) {
        throw std::logic_error("invalid static response header storage");
    }
    if (known_bit != 0 && (!std::has_single_bit(known_bit) || known_bit > last_response_header_bit)) {
        throw std::logic_error("static response header requires one known header bit");
    }
    return http_response_header_access::make(bytes_value, static_cast<std::uint32_t>(name.size()), static_cast<std::uint32_t>(n - 1 - name.size()), known_bit, false);
}

template <std::size_t... sizes>
[[nodiscard]] consteval auto static_response_headers(std::string_view name, std::uint32_t known_bit, const char (&... bytes_values)[sizes]) {
    return std::array{static_response_header(name, bytes_values, known_bit)...};
}

inline constexpr auto content_type_headers = static_response_headers(
    "Content-Type", response_header_content_type, "Content-Typetext/plain; charset=UTF-8", "Content-Typeapplication/json", "Content-Typetext/html; charset=UTF-8", "Content-Typetext/plain; charset=utf-8", "Content-Typeapplication/json; charset=utf-8", "Content-Typetext/html; charset=utf-8", "Content-Typetext/css; charset=utf-8", "Content-Typetext/javascript; charset=utf-8", "Content-Typetext/event-stream", "Content-Typeimage/png", "Content-Typeimage/jpeg", "Content-Typeimage/gif", "Content-Typeimage/svg+xml", "Content-Typeapplication/wasm", "Content-Typeapplication/octet-stream", "Content-Typeapplication/problem+json", "Content-Typeimage/apng", "Content-Typeimage/avif", "Content-Typeimage/webp", "Content-Typeimage/bmp", "Content-Typeimage/vnd.microsoft.icon", "Content-Typefont/woff", "Content-Typefont/woff2", "Content-Typefont/ttf", "Content-Typefont/otf", "Content-Typeapplication/vnd.ms-fontobject", "Content-Typetext/xml; charset=utf-8", "Content-Typeapplication/manifest+json; charset=utf-8");

inline constexpr std::array builtin_known_headers{
    static_response_header("Connection", "Connectionclose", response_header_connection),
    static_response_header("Connection", "Connectionkeep-alive", response_header_connection),
    static_response_header("Connection", "ConnectionUpgrade", response_header_connection),
    static_response_header("Accept-Ranges", "Accept-Rangesbytes", response_header_accept_ranges),
    static_response_header("Accept-Encoding", "Accept-Encodinggzip, deflate, br, zstd", response_header_accept_encoding),
    static_response_header("Accept-Encoding", "Accept-Encodingidentity", response_header_accept_encoding),
    static_response_header("Retry-After", "Retry-After1", response_header_retry_after),
    static_response_header("Content-Encoding", "Content-Encodinggzip", response_header_content_encoding),
    static_response_header("Content-Encoding", "Content-Encodingbr", response_header_content_encoding),
    static_response_header("Content-Encoding", "Content-Encodingzstd", response_header_content_encoding),
    static_response_header("Content-Encoding", "Content-Encodingdeflate", response_header_content_encoding),
    static_response_header("Transfer-Encoding", "Transfer-Encodingchunked", response_header_transfer_encoding),
    static_response_header("Cache-Control", "Cache-Controlno-store", response_header_cache_control),
    static_response_header("Cache-Control", "Cache-Controlno-cache", response_header_cache_control),
    static_response_header("Cache-Control", "Cache-Controlprivate", response_header_cache_control),
    static_response_header("Vary", "Vary*", response_header_vary),
    static_response_header("Vary", "VaryAccept-Encoding", response_header_vary),
    static_response_header("Vary", "VaryOrigin", response_header_vary),
    static_response_header("Vary", "VaryAccess-Control-Request-Headers", response_header_vary),
    static_response_header("Vary", "VaryAccess-Control-Request-Method", response_header_vary),
    static_response_header("Vary", http_response_header_access::preflight_vary_bytes, response_header_vary),
    static_response_header("Access-Control-Allow-Origin", "Access-Control-Allow-Origin*", response_header_access_control_allow_origin),
    static_response_header("Access-Control-Allow-Credentials", "Access-Control-Allow-Credentialstrue", response_header_access_control_allow_credentials),
    static_response_header("Access-Control-Allow-Methods", "Access-Control-Allow-MethodsGET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS", response_header_access_control_allow_methods),
    static_response_header("Upgrade", "Upgradewebsocket", response_header_upgrade),
    static_response_header("Upgrade", "Upgradeconnect-udp", response_header_upgrade),
    static_response_header("Capsule-Protocol", "Capsule-Protocol?1", response_header_capsule_protocol),
};

inline constexpr std::array builtin_custom_headers{
    static_response_header("X-Frame-Options", "X-Frame-OptionsDENY", 0),
    static_response_header("X-Frame-Options", "X-Frame-OptionsSAMEORIGIN", 0),
    static_response_header("Referrer-Policy", "Referrer-Policystrict-origin-when-cross-origin", 0),
    static_response_header("Referrer-Policy", "Referrer-Policyno-referrer", 0),
    static_response_header("X-XSS-Protection", "X-XSS-Protection0", 0),
    static_response_header("X-RateLimit-Reset", "X-RateLimit-Reset1", 0),
    static_response_header("Permissions-Policy", "Permissions-Policygeolocation=(), microphone=(), camera=()", 0),
    static_response_header("X-RateLimit-Remaining", "X-RateLimit-Remaining0", 0),
    static_response_header("X-Content-Type-Options", "X-Content-Type-Optionsnosniff", 0),
    static_response_header("Content-Security-Policy", "Content-Security-Policydefault-src 'self'", 0),
    static_response_header("Content-Security-Policy", "Content-Security-Policydefault-src 'none'", 0),
    static_response_header("Strict-Transport-Security", "Strict-Transport-Securitymax-age=31536000; includeSubDomains", 0),
};

[[nodiscard]] http_response_header static_content_type_header(http_content_type type) {
    switch (type) {
        case http_content_type::text_plain_utf8:
            return content_type_headers[0];
        case http_content_type::text_html_utf8:
            return content_type_headers[2];
        case http_content_type::application_json:
            return content_type_headers[1];
    }
    throw std::invalid_argument("invalid HTTP content type");
}

[[nodiscard]] const http_field_classification& classify_response_header(std::string_view key, std::string_view value) {
    validate_response_header_storage_size(key.size(), value.size());
    return classify_http_field_name(key);
}

void validate_response_header_syntax(const http_field_classification& field, std::string_view key, std::string_view value) {
    if (!field.valid_name(key)) {
        throw std::invalid_argument("invalid HTTP header name");
    }
    if (!is_valid_http_header_value(value)) {
        throw std::invalid_argument("invalid HTTP header value");
    }
}

void validate_response_header_value(const http_field_classification& field, std::string_view value, http_field_list_role role) {
    const auto kind = field.kind_;
    if (field.name_.empty()) {
        return;
    }
    http_connection_options connection_options;
    http_upgrade_protocols upgrade_protocols;
    switch (parse_http_response_control_field(kind, value, connection_options, upgrade_protocols)) {
        case http_response_control_field_status::invalid_connection:
            throw std::invalid_argument("invalid HTTP Connection header");
        case http_response_control_field_status::invalid_upgrade:
            throw std::invalid_argument("invalid HTTP Upgrade header");
        case http_response_control_field_status::te_forbidden:
            throw std::invalid_argument("TE is not a response field");
        case http_response_control_field_status::ok:
            break;
    }
    if (!valid_response_field_value(field, value, role)) {
        throw std::invalid_argument("invalid HTTP response field value");
    }
}

// Forwarded lines can have BWS or no name. Never mistake an attribute
// for the cookie name, or apply the user agent's size limits to a sender.
[[nodiscard]] std::string_view set_cookie_name(std::string_view value) noexcept {
    const auto end = value.find_first_of("=;");
    return end != std::string_view::npos && value[end] == '=' ? http_trim_ows(value.substr(0, end)) : std::string_view{};
}

// RFC 10025 §4.1.1: compare complete, case-sensitive names, not paths.
// Forwarded lines retain their original order and do not count as generated.
[[nodiscard]] bool unique_generated_cookie_names(const http_header_range_view& headers) {
    http_header_descriptor_storage<std::string_view, 8> names;
    for (const auto& header : headers) {
        if (!header.forwarded() && http_ascii_equals_ignore_case(header.name(), "Set-Cookie")) {
            names.append(set_cookie_name(header.value()));
        }
    }
    auto sorted = names.mutable_view();
    std::ranges::sort(sorted);
    return std::ranges::adjacent_find(sorted) == sorted.end();
}

void require_appendable_header(const http_field_classification& field, const http_response_headers& headers, std::string_view value, http_field_list_role role) {
    if (field.response_singleton_bit() != 0) {
        throw std::invalid_argument("HTTP response header cannot be appended");
    }
    if (is_dictionary_field(field.kind_)) {
        for (const auto& prior : headers) {
            if (http_ascii_equals_ignore_case(prior.name(), field.name_) && (role == http_field_list_role::sender || http_response_header_access::field_role(prior) == http_field_list_role::sender)) {
                const std::array next{http_header_view{field.name_, value}};
                if (!unique_dictionary_keys(field.name_, next, headers)) {
                    throw std::invalid_argument("repeated HTTP response dictionary key");
                }
                break;
            }
        }
    }
    if (response_list_checked_on_insertion(field.kind_)) {
        const bool exclusive = exclusive_response_list_line(field.kind_, value);
        for (const auto& prior : headers) {
            if ((exclusive || exclusive_response_list_line(field.kind_, prior.value())) && http_ascii_equals_ignore_case(prior.name(), field.name_) && (role == http_field_list_role::sender || http_response_header_access::field_role(prior) == http_field_list_role::sender)) {
                throw std::invalid_argument("HTTP list field value must stand alone");
            }
        }
    }
}

template <typename headers_type>
[[nodiscard]] bool valid_response_challenge_list(const headers_type& headers, std::string_view name, bool require_challenge) {
    // RFC 9110 §§11.2–11.3, 11.6.1: commas can separate either challenges
    // or parameters of the same challenge, even across field lines.
    http_header_descriptor_storage<std::string_view, 8> parameters;
    const auto unique_parameters = [&parameters]() {
        auto names = parameters.mutable_view();
        if (names.size() < 2) {
            return true;
        }
        std::ranges::sort(names, [](std::string_view left, std::string_view right) noexcept {
            return std::ranges::lexicographical_compare(left, right, {}, http_ascii_to_lower, http_ascii_to_lower);
        });
        return std::ranges::adjacent_find(names, http_ascii_equals_ignore_case) == names.end();
    };
    bool quoted = false;
    bool generated_empty = false;
    bool accepts_parameters = false;
    std::size_t lines = 0;
    for (const auto& header : headers) {
        if (!http_ascii_equals_ignore_case(header.name(), name)) {
            continue;
        }
        ++lines;
        const auto role = header.forwarded() ? http_field_list_role::recipient : http_field_list_role::sender;
        const auto line = header.value();
        if (!quoted && line.empty() && role == http_field_list_role::sender) {
            generated_empty = true;
            continue;
        }
        const auto accept = [&](std::string_view member, bool continued) {
            if (continued) {
                // The joining comma belongs to the preceding parameter value.
                return consume_http_list_quoted_tail(member) && member.empty();
            }
            const auto size = http_token_prefix_size(member);
            if (size == 0) {
                return false;
            }
            // In a received continuation, SP before '=' is BWS, not the
            // separator between a new scheme and its credentials.
            if (size == member.size() || (member[size] == ' ' && !http_trim_ows(member.substr(size)).starts_with('='))) {
                if (!unique_parameters()) {
                    return false;
                }
                parameters.clear();
                require_challenge = false;
                if (size == member.size()) {
                    // RFC 9110 §§5.6.1.2, 11.3: a received #auth-param can
                    // start with an empty element. The list scanner trimmed
                    // the required SP after the scheme; check the original line.
                    const auto end = static_cast<std::size_t>(member.data() - line.data()) + size;
                    accepts_parameters = role == http_field_list_role::recipient && line.substr(end).starts_with(' ');
                    return true;
                }
                member.remove_prefix(member.find_first_not_of(' ', size));
                if (is_valid_http_token68(member)) {
                    accepts_parameters = false;
                    return true;
                }
                accepts_parameters = true;
            } else if (!accepts_parameters) {
                return false;
            }
            const auto parameter = http_auth_param_name(member, role);
            if (parameter.empty()) {
                return false;
            }
            parameters.append(parameter);
            return true;
        };
        if (!visit_http_list_line(line, quoted, accept, role)) {
            return false;
        }
    }
    // Received empty members do not count (§5.6.1.2). Only a locally
    // generated empty list must occupy the entire field by itself.
    return !require_challenge && (!generated_empty || lines == 1) && !quoted && unique_parameters();
}

}  // namespace

template <typename headers_type>
bool response_metadata_state::complete(const headers_type& headers, http_status_code status) const {
    if (!valid_range_units()) {
        return false;
    }
    // RFC 9110 §§11.6.1, 11.7.1: only an optional WWW-Authenticate
    // may be an empty #challenge. Proxy-Authenticate always needs a challenge.
    const bool unauthorized = status == http_status::unauthorized;
    if ((www_authenticate_ || unauthorized) && !valid_response_challenge_list(headers, "WWW-Authenticate", unauthorized)) {
        return false;
    }
    return !(proxy_authenticate_ || status == http_status::proxy_authentication_required) || valid_response_challenge_list(headers, "Proxy-Authenticate", true);
}

bool http_unframed_response_sender_validator::complete(const http_header_range_view& headers) const {
    if (metadata_.has_set_cookie() && headers.size() > 1 && !unique_generated_cookie_names(headers)) {
        return false;
    }
    return lists_.complete(headers) && metadata_.complete(headers, http_status::ok);
}

bool valid_http_response_metadata(const http_response_headers& headers, http_status_code status) {
    if (http_response_header_state_access::validated(headers, status)) {
        return true;
    }
    // 206 and 416 have their own stricter Content-Range checks.
    const auto checked = response_header_allow | response_header_trailer | response_header_accept_ranges | response_header_etag | response_header_vary | response_header_cache_control |
        response_cors_lists | response_header_access_control_allow_origin | response_header_access_control_allow_credentials | response_header_access_control_max_age |
        response_header_accept | response_header_accept_encoding | response_header_date | response_header_last_modified | response_header_expires | response_header_retry_after | response_header_age | response_header_server |
        (status == http_status::partial_content || status == http_status::range_not_satisfiable ? 0U : response_header_content_range);
    const auto bits = http_response_header_state_access::known_bits(headers);
    if ((bits & checked) == 0 && headers.size() == static_cast<std::size_t>(std::popcount(bits))) {
        // Every line is indexed, so neither challenge field is present.
        return status != http_status::unauthorized && status != http_status::proxy_authentication_required;
    }
    response_metadata_state state;
    for (const auto& header : headers) {
        const auto bit = http_response_header_access::known_bit(header);
        const auto role = http_response_header_access::field_role(header);
        if (bit == 0 && role == http_field_list_role::sender) {
            state.observe_generated_extension(header.name());
        } else if ((bit & checked) != 0 && !state.accept(bit, header.value(), role)) {
            return false;
        }
    }
    return state.complete(headers, status);
}

bool valid_partial_response_fields(const http_response_headers& headers, std::optional<std::uint64_t> content_length) noexcept {
    const auto* range = http_response_header_state_access::known_header(headers, response_header_content_range);
    if (const auto* content_type = http_response_header_state_access::known_header(headers, response_header_content_type)) {
        const auto [type, parameters] = split_http_field_parameters(content_type->value());
        if (http_ascii_equals_ignore_case(type, "multipart/byteranges")) {
            // Locally generated Content-Type already checked the boundary on insertion.
            return !range && content_length != 0 && (http_response_header_access::field_role(*content_type) == http_field_list_role::sender || multipart_boundary_from_parameters(parameters, "byteranges").has_value());
        }
    }
    return range && valid_content_range(range->value(), http_response_header_access::field_role(*range) == http_field_list_role::recipient ? content_range_use::forwarded_partial : content_range_use::partial, content_length);
}

}  // namespace ruvia::detail

namespace ruvia {

template <typename predicate_type>
bool http_response_headers::erase_headers_if(iterator first, predicate_type matches) noexcept {
    auto* const last = mutable_end();
    auto* write = first;
    for (auto* read = first; read != last; ++read) {
        if (matches(*read)) {
            release_header(*read);
            continue;
        }
        if (write != read) {
            *write = *read;
        }
        ++write;
    }
    if (write == last) {
        return false;
    }
    truncate(write);
    rebuild_known_header_index();
    return true;
}

template <typename mutation_type>
http_response_header& http_response_headers::upsert_header(std::string_view key, std::uint32_t known_bit, mutation_type&& mutate) {
    if (const auto index = find_header_index(key, known_bit)) {
        auto* const existing = data() + *index;
        const bool was_appended = existing->append_;
        auto& header_value = mutate(existing);
        return was_appended ? collapse_response_headers(header_value, known_bit) : header_value;
    }
    const auto index = size();
    auto& header_value = mutate(nullptr);
    record_known_header_index(known_bit, index);
    return header_value;
}

http_response_headers::http_response_headers() noexcept = default;
http_response_headers::~http_response_headers() {
    clear();
}
http_response_headers::http_response_headers(http_response_headers&& other) noexcept {
    move_from(std::move(other));
}

void http_response_headers::reserve(std::size_t count) {
    if (count <= inline_capacity) {
        return;
    }
    if (spilled_) {
        detail::reserve_geometric(heap_, count);
        return;
    }
    heap_.clear();
    heap_.reserve((std::max)(inline_capacity * 2, count));
    heap_.insert(heap_.end(), inline_.begin(), inline_.begin() + size_);
    spilled_ = true;
}

http_response_header& http_response_headers::append_prepared_header(http_response_header header_value) noexcept {
    validated_status_ = 0;
    if (!spilled_) {
        if (size_ == inline_capacity) {
            std::terminate();
        }
        inline_[size_] = header_value;
        return inline_[size_++];
    }
    if (heap_.size() == heap_.capacity()) {
        std::terminate();
    }
    heap_.push_back(header_value);
    return heap_.back();
}

http_response_header* http_response_headers::data() noexcept {
    validated_status_ = 0;
    return spilled_ ? heap_.data() : inline_.data();
}

const http_response_header* http_response_headers::data() const noexcept {
    return spilled_ ? heap_.data() : inline_.data();
}

void http_response_headers::clear() noexcept {
    auto* items = data();
    for (std::size_t i = 0, count = size(); i < count; ++i) {
        release_header(items[i]);
    }
    if (spilled_) {
        heap_.clear();
    }
    size_ = 0;
    known_header_bits_ = 0;
}

void http_response_headers::move_from(http_response_headers&& other) noexcept {
    validated_status_ = std::exchange(other.validated_status_, 0);
    known_header_bits_ = std::exchange(other.known_header_bits_, 0U);
    if (known_header_bits_ != 0) {
        known_header_indexes_ = other.known_header_indexes_;
    }
    if (other.spilled_) {
        spilled_ = true;
        heap_ = std::move(other.heap_);
        size_ = heap_.size();
        other.spilled_ = false;
        other.size_ = 0;
        return;
    }
    std::copy_n(other.inline_.begin(), other.size_, inline_.begin());
    size_ = other.size_;
    other.size_ = 0;
}

http_response_header http_response_headers::make_header(std::string_view name, std::string_view value, std::uint32_t known_bit) {
    const auto builtin = make_static_header(name, value, known_bit);
    return builtin ? *builtin : make_owned_header(name, value, known_bit);
}

http_response_header http_response_headers::make_owned_header(std::string_view name, std::string_view value, std::uint32_t known_bit) {
    auto header_value = make_uninitialized_header(name, value.size(), known_bit);
    if (!value.empty()) {
        std::memcpy(detail::http_response_header_access::value_begin(header_value), value.data(), value.size());
    }
    return header_value;
}

http_response_header http_response_headers::copy_header(const http_response_header& source) {
    if (!source.owned_) {
        return source;
    }
    auto copy = make_owned_header(source.name(), source.value(), source.known_bit_);
    copy.append_ = source.append_;
    copy.received_ = source.received_;
    return copy;
}

http_response_header http_response_headers::make_uninitialized_header(std::string_view name, std::size_t value_size, std::uint32_t known_bit) {
    detail::validate_response_header_storage_size(name.size(), value_size);
    const auto total = name.size() + value_size;
    char* bytes_value = nullptr;
    if (total > 0) {
        auto owned = std::make_unique_for_overwrite<char[]>(total);
        if (!name.empty()) {
            std::memcpy(owned.get(), name.data(), name.size());
        }
        bytes_value = owned.release();
    }
    return detail::http_response_header_access::make(bytes_value, static_cast<std::uint32_t>(name.size()), static_cast<std::uint32_t>(value_size), known_bit, true);
}

std::optional<http_response_header> http_response_headers::make_static_header(std::string_view name, std::string_view value, std::uint32_t known_bit) noexcept {
    if (known_bit == 0) {
        for (const auto& entry : detail::builtin_custom_headers) {
            if (entry.name() == name && entry.value() == value) {
                return entry;
            }
        }
        return std::nullopt;
    }
    if (known_bit == detail::response_header_content_type) {
        if (name != "Content-Type") {
            return std::nullopt;
        }
        for (const auto& entry : detail::content_type_headers) {
            if (entry.value() == value) {
                return entry;
            }
        }
        return std::nullopt;
    }
    for (const auto& entry : detail::builtin_known_headers) {
        if (entry.known_bit_ == known_bit && entry.name() == name && entry.value() == value) {
            return entry;
        }
    }
    return std::nullopt;
}

void http_response_headers::release_header(http_response_header& header_value) noexcept {
    const char* const bytes = std::exchange(header_value.bytes_, nullptr);
    const bool owned = std::exchange(header_value.owned_, false);
    header_value.name_size_ = 0;
    header_value.value_size_ = 0;
    header_value.known_bit_ = 0;
    header_value.append_ = false;
    header_value.received_ = false;
    if (owned && bytes != nullptr) {
        const std::unique_ptr<const char[]> retired(bytes);
    }
}

void http_response_headers::truncate(iterator new_end) noexcept {
    if (spilled_) {
        heap_.erase(heap_.begin() + (new_end - heap_.data()), heap_.end());
        return;
    }
    size_ = static_cast<std::size_t>(new_end - inline_.data());
}

http_response_header& http_response_headers::append_header(http_response_header header_value) {
    std::unique_ptr<const char[]> pending(header_value.owned_ ? header_value.bytes_ : nullptr);
    reserve(size() + 1);
    auto& appended = append_prepared_header(header_value);
    (void)pending.release();
    return appended;
}

http_response_header& http_response_headers::assign_uninitialized_value(http_response_header& header_value, std::string_view name, std::size_t value_size, std::uint32_t known_bit) {
    const auto stored_size = static_cast<std::size_t>(header_value.name_size_) + header_value.value_size_;
    if (header_value.owned_ && header_value.bytes_ != nullptr && name.size() <= stored_size && value_size == stored_size - name.size() && !detail::response_header_storage_overlaps(header_value, name)) {
        std::memcpy(const_cast<char*>(header_value.bytes_), name.data(), name.size());
        header_value.name_size_ = static_cast<std::uint32_t>(name.size());
        header_value.value_size_ = static_cast<std::uint32_t>(value_size);
        header_value.known_bit_ = known_bit;
        header_value.append_ = false;
        header_value.received_ = false;
        return header_value;
    }
    const auto replacement = make_uninitialized_header(name, value_size, known_bit);
    release_header(header_value);
    header_value = replacement;
    return header_value;
}

void http_response_headers::assign(http_response_header& header_value, std::string_view name, std::string_view value, std::uint32_t known_bit) {
    if (const auto static_header = make_static_header(name, value, known_bit)) {
        release_header(header_value);
        header_value = *static_header;
        return;
    }
    if (header_value.owned_ && detail::response_header_storage_overlaps(header_value, value)) {
        const auto replacement = make_owned_header(name, value, known_bit);
        release_header(header_value);
        header_value = replacement;
        return;
    }
    assign_uninitialized_value(header_value, name, value.size(), known_bit);
    if (!value.empty()) {
        std::memcpy(detail::http_response_header_access::value_begin(header_value), value.data(), value.size());
    }
}

namespace {

inline constexpr std::size_t allow_header_method_slots = static_cast<std::size_t>(http_known_method::unknown);

[[nodiscard]] std::size_t allow_header_value_size(std::uint32_t method_mask, std::span<const std::string_view> extension_methods) {
    std::size_t size = 0;
    std::size_t count = 0;
    const auto add_method = [&](std::size_t token_size) {
        const auto sep = count == 0 ? std::size_t{0} : std::size_t{2};
        detail::validate_response_header_storage_size(std::string_view("Allow").size() + size, sep);
        size += sep;
        detail::validate_response_header_storage_size(std::string_view("Allow").size() + size, token_size);
        size += token_size;
        ++count;
    };
    for (std::size_t i = 0; i < allow_header_method_slots; ++i) {
        if ((method_mask & (1U << i)) != 0) {
            add_method(known_http_method_token(static_cast<http_known_method>(i)).size());
        }
    }
    for (const auto token : extension_methods) {
        add_method(token.size());
    }
    return size;
}

void write_allow_header_value(http_response_header& header_value, std::uint32_t method_mask, std::span<const std::string_view> extension_methods) {
    detail::http_raw_wire_sink sink(detail::http_response_header_access::value_begin(header_value));
    bool first = true;
    const auto append = [&](std::string_view token) {
        if (!first) {
            sink.append(", ");
        }
        first = false;
        sink.append(token);
    };
    for (std::size_t i = 0; i < allow_header_method_slots; ++i) {
        if ((method_mask & (1U << i)) != 0) {
            append(known_http_method_token(static_cast<http_known_method>(i)));
        }
    }
    for (const auto token : extension_methods) {
        append(token);
    }
    if (sink.position() != detail::http_response_header_access::value_end(header_value)) {
        throw std::logic_error("failed to format HTTP Allow header");
    }
}

[[nodiscard]] bool response_header_mode_appends(http_response_header_mode mode) {
    if (mode == http_response_header_mode::replace) {
        return false;
    }
    if (mode == http_response_header_mode::append) {
        return true;
    }
    throw std::invalid_argument("invalid HTTP response header mode");
}

}  // namespace

bool http_methods_view::contains(std::string_view token) const noexcept {
    const auto method = classify_http_method(token);
    return method == http_known_method::unknown ? std::ranges::find(extensions_, token) != extensions_.end() : contains(method);
}

http_methods::http_methods(http_methods_view methods) :
    known_(methods.known_mask()) {
    tokens_.reserve(methods.extensions().size());
    views_.reserve(methods.extensions().size());
    for (auto token : methods.extensions()) {
        views_.emplace_back(tokens_.emplace_back(token));
    }
}

http_methods::http_methods(const http_methods& other) :
    http_methods(static_cast<http_methods_view>(other)) {}

http_methods& http_methods::operator=(const http_methods& other) {
    if (this != &other) {
        *this = http_methods(other);
    }
    return *this;
}

http_methods::http_methods(http_methods&& other) noexcept :
    known_(std::exchange(other.known_, 0)),
    tokens_(std::move(other.tokens_)),
    views_(std::move(other.views_)) {}

http_methods& http_methods::operator=(http_methods&& other) noexcept {
    if (this != &other) {
        known_ = std::exchange(other.known_, 0);
        tokens_ = std::move(other.tokens_);
        views_ = std::move(other.views_);
    }
    return *this;
}

void http_methods::add(http_known_method method) {
    const auto bit = http_known_method_bit(method);
    if (!bit) {
        throw std::invalid_argument("unknown HTTP method requires a token");
    }
    known_ |= bit;
}

void http_methods::add(std::string_view token) {
    if (const auto method = classify_http_method(token); method != http_known_method::unknown) {
        add(method);
        return;
    }
    if (!is_valid_http_method_token(token)) {
        throw std::invalid_argument("invalid HTTP Allow method");
    }
    if (std::ranges::find(views_, token) != views_.end()) {
        return;
    }
    // Reserve descriptors first. If token storage grows, rebind short strings.
    if (views_.size() == views_.capacity()) {
        views_.reserve(views_.empty() ? 1 : 2 * views_.size());
    }
    const bool relocate = tokens_.size() == tokens_.capacity();
    tokens_.emplace_back(token);
    if (relocate) {
        views_.clear();
        for (const auto& value : tokens_) {
            views_.emplace_back(value);
        }
    } else {
        views_.emplace_back(tokens_.back());
    }
}

void http_response_headers::allow_methods(http_methods_view methods) {
    const auto method_mask = methods.known_mask();
    const auto extension_methods = methods.extensions();
    const auto value_size = allow_header_value_size(method_mask, extension_methods);
    for (const auto token : extension_methods) {
        if (!is_valid_http_method_token(token)) {
            throw std::invalid_argument("invalid HTTP Allow method");
        }
    }
    if (!extension_methods.empty()) {
        if (const auto index = find_header_index("Allow", detail::response_header_allow)) {
            auto& retained = data()[*index];
            const auto borrows = std::ranges::any_of(extension_methods, [&](std::string_view token) noexcept {
                if (!retained.append_) {
                    return detail::response_header_storage_overlaps(retained, token);
                }
                return std::ranges::any_of(*this, [token](const http_response_header& existing) noexcept {
                    return existing.known_bit_ == detail::response_header_allow && detail::response_header_storage_overlaps(existing, token);
                });
            });
            if (borrows) {
                auto prepared = make_uninitialized_header("Allow", value_size, detail::response_header_allow);
                try {
                    write_allow_header_value(prepared, method_mask, extension_methods);
                } catch (...) {
                    release_header(prepared);
                    throw;
                }
                (void)replace_header(retained, prepared);
                return;
            }
        }
    }
    auto& header_value = prepare_header_value_storage("Allow", value_size, detail::response_header_allow);
    write_allow_header_value(header_value, method_mask, extension_methods);
}

void http_response_headers::content_range(http_content_range_spec spec) {
    const auto offset = spec.offset_.value();
    const auto length = spec.length_.value();
    const auto size = spec.total_.value();
    if (length == 0) {
        throw std::logic_error("file response byte range length must not be zero");
    }
    if (offset > size || length > size - offset) {
        throw std::logic_error("file response byte range is outside the representation");
    }
    const http_byte_range range{.offset_ = offset, .length_ = length};
    const auto value_size = detail::http_content_range_fixed_size(size) + detail::http_content_range_bounds_size(range);
    auto& header_value = prepare_header_value_storage("Content-Range", value_size, detail::response_header_content_range);
    detail::http_raw_wire_sink sink(detail::http_response_header_access::value_begin(header_value));
    detail::emit_http_content_range(sink, range, size);
    detail::check_http_wire_end(sink.position(), detail::http_response_header_access::value_end(header_value));
}

void http_response_headers::content_range_unsatisfied(http_content_length size_value) {
    const auto size = size_value.value();
    constexpr std::string_view prefix = "bytes */";
    const auto value_size = prefix.size() + decimal_size(size);
    auto& header_value = prepare_header_value_storage("Content-Range", value_size, detail::response_header_content_range);
    detail::http_raw_wire_sink sink(detail::http_response_header_access::value_begin(header_value));
    sink.append(prefix);
    sink.append_unsigned(size);
    detail::check_http_wire_end(sink.position(), detail::http_response_header_access::value_end(header_value));
}

void http_response_headers::record_known_header_index(std::uint32_t known_bit, std::size_t index) noexcept {
    if (known_bit == 0 || (known_header_bits_ & known_bit) != 0) {
        return;
    }
    known_header_bits_ |= known_bit;
    if (const auto slot = detail::response_known_header_slot(known_bit); slot < known_header_indexes_.size()) {
        known_header_indexes_[slot] = index < static_cast<std::size_t>((std::numeric_limits<std::int16_t>::max)()) ? static_cast<std::int16_t>(index + 1) : std::int16_t{-1};
    }
}

std::optional<std::size_t> http_response_headers::find_header_index(std::string_view key, std::uint32_t known_bit) const noexcept {
    if (known_bit != 0 && (known_header_bits_ & known_bit) == 0) {
        return std::nullopt;
    }
    if (const auto slot = detail::response_known_header_slot(known_bit); slot < known_header_indexes_.size() && known_header_indexes_[slot] > 0) {
        return static_cast<std::size_t>(known_header_indexes_[slot] - 1);
    }
    const auto* const items = data();
    for (std::size_t index = 0, count = size(); index < count; ++index) {
        if (detail::response_header_matches(items[index], key, known_bit)) {
            return index;
        }
    }
    return std::nullopt;
}

http_response_header& http_response_headers::prepare_header_value_storage(std::string_view key, std::size_t value_size, std::uint32_t known_bit) {
    return upsert_header(key, known_bit, [&](http_response_header* existing) -> http_response_header& {
        return existing != nullptr ? assign_uninitialized_value(*existing, key, value_size, known_bit) : append_header(make_uninitialized_header(key, value_size, known_bit));
    });
}

std::optional<std::string_view> http_response_headers::header(std::string_view name) const& noexcept {
    if (const auto index = find_header_index(name, detail::classify_http_field_name(name).response_bit_)) {
        return data()[*index].value();
    }
    return std::nullopt;
}

unique_lookup<std::string_view> http_response_headers::unique_header(std::string_view name) const& noexcept {
    unique_lookup<std::string_view> result;
    const auto known_bit = detail::classify_http_field_name(name).response_bit_;
    const auto first = find_header_index(name, known_bit);
    if (!first.has_value()) {
        return result;
    }
    const auto* const items = data();
    const auto& first_item = items[*first];
    result.add_occurrence(first_item.value());
    if (!first_item.append_) {
        return result;
    }
    for (std::size_t index = *first + 1, count = size(); index < count; ++index) {
        if (detail::response_header_matches(items[index], name, known_bit)) {
            result.add_occurrence(items[index].value());
            break;
        }
    }
    return result;
}

void http_response_headers::rebuild_known_header_index() noexcept {
    known_header_bits_ = 0;
    const auto* const first = data();
    for (std::size_t i = 0, count = size(); i < count; ++i) {
        if (first[i].known_bit_ != 0) {
            record_known_header_index(first[i].known_bit_, i);
        }
    }
}

void http_response_headers::content_type(http_content_type type) {
    publish_header(detail::static_content_type_header(type));
}

void http_response_headers::set_cookie(const set_cookie_plan& plan) {
    auto* retained = find_set_cookie_header(plan.name(), plan.wire_prefix());
    if (retained == nullptr || detail::response_header_storage_overlaps(*retained, plan.name_) || detail::response_header_storage_overlaps(*retained, plan.value_) || detail::response_header_storage_overlaps(*retained, plan.path_) || detail::response_header_storage_overlaps(*retained, plan.domain_)) {
        auto prepared = make_uninitialized_header("Set-Cookie", plan.size(), detail::response_header_set_cookie);
        plan.write_fields(detail::http_response_header_access::value_begin(prepared));
        if (retained == nullptr) {
            append_occurrence(prepared);
            return;
        }
        release_header(*retained);
        *retained = prepared;
    } else {
        assign_uninitialized_value(*retained, "Set-Cookie", plan.size(), detail::response_header_set_cookie);
        plan.write_fields(detail::http_response_header_access::value_begin(*retained));
    }
    finish_cookie_replacement(*retained);
}

http_response_header* http_response_headers::find_set_cookie_header(std::string_view name, std::string_view prefix) noexcept {
    const auto first = find_header_index("Set-Cookie", detail::response_header_set_cookie);
    if (!first || name.empty()) {
        return nullptr;
    }
    for (auto* ptr = mutable_begin() + *first; ptr != mutable_end(); ++ptr) {
        if (ptr->known_bit_ == detail::response_header_set_cookie) {
            const auto wire = detail::set_cookie_name(ptr->value());
            if (wire.starts_with(prefix) && wire.substr(prefix.size()) == name) {
                return ptr;
            }
        }
    }
    return nullptr;
}

void http_response_headers::finish_cookie_replacement(http_response_header& retained) noexcept {
    retained.append_ = true;
    // An ordered batch can contain several paths for one name, irrespective
    // of the role of the first line. A whole-cookie replacement removes all.
    const auto name = detail::set_cookie_name(retained.value());
    erase_headers_if(&retained + 1, [name](const http_response_header& field) noexcept {
        return field.known_bit_ == detail::response_header_set_cookie && detail::set_cookie_name(field.value()) == name;
    });
}

http_response_header& http_response_headers::replace_header(http_response_header& existing, http_response_header prepared) noexcept {
    const bool was_appended = existing.append_;
    release_header(existing);
    existing = prepared;
    return was_appended ? collapse_response_headers(existing, prepared.known_bit_) : existing;
}

void http_response_headers::publish_header(http_response_header prepared) {
    (void)upsert_header(prepared.name(), prepared.known_bit_, [&](http_response_header* existing) -> http_response_header& {
        if (existing != nullptr) {
            release_header(*existing);
            *existing = prepared;
            return *existing;
        }
        return append_header(prepared);
    });
}

void http_response_headers::write_field(std::string_view key, std::string_view value, std::uint32_t known_bit, bool append) {
    if (append) {
        if (known_bit == detail::response_header_set_cookie) {
            key = "Set-Cookie";
            if (auto* retained = find_set_cookie_header(detail::set_cookie_name(value))) {
                assign(*retained, key, value, known_bit);
                finish_cookie_replacement(*retained);
                return;
            }
        }
        append_occurrence(make_header(key, value, known_bit));
        return;
    }
    (void)upsert_header(key, known_bit, [&](http_response_header* existing) -> http_response_header& {
        if (existing != nullptr) {
            assign(*existing, key, value, known_bit);
            return *existing;
        }
        return append_header(make_header(key, value, known_bit));
    });
}

void http_response_headers::header(std::string_view key, std::string_view value, http_response_header_mode mode) {
    const auto& field = detail::classify_response_header(key, value);
    detail::validate_response_header_syntax(field, key, value);
    detail::validate_response_header_value(field, value, http_field_list_role::sender);
    const bool append = response_header_mode_appends(mode);
    if (append) {
        detail::require_appendable_header(field, *this, value, http_field_list_role::sender);
    }
    write_field(key, value, field.response_bit_, append);
}

void http_response_headers::remove_header(std::string_view key) noexcept {
    if (!detail::response_header_storage_size_fits(key.size(), 0) || !is_valid_http_header_name(key)) {
        return;
    }
    (void)remove_header_validated(key, detail::classify_http_field_name(key).response_bit_);
}

void http_response_headers::append_occurrence(http_response_header prepared) {
    const auto first = find_header_index(prepared.name(), prepared.known_bit_);
    const auto index = size();
    prepared.append_ = true;
    (void)append_header(prepared);
    if (first) {
        data()[*first].append_ = true;
    } else {
        record_known_header_index(prepared.known_bit_, index);
    }
}

http_response_header& http_response_headers::collapse_response_headers(http_response_header& retained, std::uint32_t known_bit) noexcept {
    const auto key = retained.name();
    erase_headers_if(&retained + 1, [key, known_bit](const http_response_header& field) noexcept {
        return detail::response_header_matches(field, key, known_bit);
    });
    return retained;
}

bool http_response_headers::remove_header_validated(std::string_view key, std::uint32_t known_bit) noexcept {
    if (known_bit != 0) {
        return remove_known_headers(known_bit);
    }
    http_response_header retired_key_header;
    const bool removed = erase_headers_if(mutable_begin(), [&key, &retired_key_header](http_response_header& field) noexcept {
        if (!http_ascii_equals_ignore_case(field.name(), key)) {
            return false;
        }
        if (retired_key_header.bytes_ == nullptr) {
            retired_key_header = std::exchange(field, http_response_header{});
            key = retired_key_header.name();
        }
        return true;
    });
    if (removed) {
        release_header(retired_key_header);
    }
    return removed;
}

bool http_response_headers::remove_known_headers(std::uint32_t bits) noexcept {
    return (known_header_bits_ & bits) != 0 && erase_headers_if(mutable_begin(), [bits](const http_response_header& field) noexcept {
        return (field.known_bit_ & bits) != 0;
    });
}

void http_response_headers::remove_headers_if(void* context, bool (*matches)(void*, std::string_view) noexcept) noexcept {
    erase_headers_if(mutable_begin(), [context, matches](const http_response_header& field) noexcept {
        return matches(context, field.name());
    });
}

http_response_headers http_response_headers::clone(std::size_t additional_headers) const {
    const auto existing = size();
    if (additional_headers > heap_.max_size() - existing) {
        throw std::length_error("HTTP response header table is too large");
    }
    http_response_headers copy;
    copy.reserve(existing + additional_headers);
    for (const auto& field : *this) {
        (void)copy.append_prepared_header(copy.copy_header(field));
    }
    copy.known_header_bits_ = known_header_bits_;
    if (known_header_bits_ != 0) {
        copy.known_header_indexes_ = known_header_indexes_;
    }
    return copy;
}

void http_response_headers::commit(http_response_headers&& staged) noexcept {
    if (this == &staged) {
        return;
    }
    std::destroy_at(this);
    std::construct_at(this, std::move(staged));
}

struct http_response_headers::batch_builder final {
    enum class mode : std::uint8_t { apply,
        forward,
        freshen };

    // Replacements and removals are disjoint. Reserve for the resulting
    // block before releasing any header that the caller might have borrowed.
    template <typename predicate_type>
    static void commit_prepared(http_response_headers& dst, http_response_headers& prepared, predicate_type remove) {
        const auto removed = static_cast<std::size_t>(std::ranges::count_if(dst, remove));
        std::size_t additions = 0;
        for (const auto& item : prepared) {
            if (!dst.find_header_index(item.name(), item.known_bit_)) {
                ++additions;
            }
        }
        dst.reserve(dst.size() - removed + additions);
        if (removed != 0) {
            dst.erase_headers_if(dst.mutable_begin(), remove);
        }
        for (const auto& item : prepared) {
            if (const auto index = dst.find_header_index(item.name(), item.known_bit_)) {
                (void)dst.replace_header(dst.data()[*index], item);
            } else {
                const auto pos = dst.size();
                (void)dst.append_prepared_header(item);
                dst.record_known_header_index(item.known_bit_, pos);
            }
        }
        prepared.truncate(prepared.mutable_begin());
    }

    static void set_known(http_response_headers& headers, std::span<const detail::http_response_header_batch_access::known_field> fields) {
        if (fields.empty()) {
            return;
        }
        if (fields.size() == 1) {
            const auto& [line, bit] = fields.front();
            detail::validate_response_header_storage_size(line.name().size(), line.value().size());
            headers.write_field(line.name(), line.value(), bit, false);
            return;
        }
        http_response_headers prepared;
        for (const auto& field : fields) {
            detail::validate_response_header_storage_size(field.line_.name().size(), field.line_.value().size());
            (void)prepared.append_header(prepared.make_header(field.line_.name(), field.line_.value(), field.bit_));
        }
        commit_prepared(headers, prepared, [](const http_response_header&) noexcept {
            return false;
        });
    }

    [[nodiscard]] static http_response_headers build(const http_response_headers* original, const detail::http_response_header_batch_access::field_update& update, mode batch_mode, std::size_t additional_fields = 0) {
        const auto& fields = update.fields_;
        const auto original_size = original != nullptr ? original->size() : std::size_t{0};
        http_response_headers incoming;
        const auto available = incoming.heap_.max_size() - original_size;
        if (fields.size() > available || additional_fields > available - fields.size()) {
            throw std::length_error("HTTP response header table is too large");
        }
        if (fields.size() > inline_capacity) {
            incoming.reserve(fields.size());
        }
        std::size_t generated_cookies = 0;
        for (const auto field : fields) {
            const bool received = batch_mode == mode::forward || field.forwarded();
            if (batch_mode == mode::apply && received && is_http_hop_by_hop_field_name(field.name())) {
                throw std::invalid_argument("forwarded response options require end-to-end fields");
            }
            const auto role = received ? http_field_list_role::recipient : http_field_list_role::sender;
            const auto& classification = detail::classify_response_header(field.name(), field.value());
            const auto bit = classification.response_bit_;
            const auto builtin = make_static_header(field.name(), field.value(), bit);
            if (!builtin) {
                if (batch_mode != mode::freshen) {
                    detail::validate_response_header_syntax(classification, field.name(), field.value());
                }
                detail::validate_response_header_value(classification, field.value(), role);
            }
            if (batch_mode == mode::apply && !received && bit == detail::response_header_set_cookie) {
                ++generated_cookies;
            }
            const auto first = incoming.find_header_index(field.name(), bit);
            if (!first) {
                auto prepared = builtin ? *builtin : incoming.make_owned_header(field.name(), field.value(), bit);
                prepared.received_ = received;
                const auto pos = incoming.size();
                (void)incoming.append_header(prepared);
                incoming.record_known_header_index(bit, pos);
                continue;
            }
            detail::require_appendable_header(classification, incoming, field.value(), role);
            auto& retained = incoming.data()[*first];
            const auto name = bit == detail::response_header_set_cookie ? std::string_view("Set-Cookie") : field.name();
            auto prepared = builtin && builtin->name() == name ? *builtin : incoming.make_owned_header(name, field.value(), bit);
            prepared.received_ = received;
            prepared.append_ = true;
            retained.append_ = true;
            (void)incoming.append_header(prepared);
        }

        if (generated_cookies > 1 && !detail::unique_generated_cookie_names(fields)) {
            throw std::invalid_argument("repeated generated Set-Cookie name");
        }
        if (original_size == 0) {
            if (incoming.size() > inline_capacity && additional_fields != 0) {
                incoming.reserve(incoming.size() + additional_fields);
            }
            return incoming;
        }

        const auto discard_bits = batch_mode == mode::forward ? detail::response_header_content_length | detail::response_header_transfer_encoding : 0U;
        detail::http_header_descriptor_storage<bool, 64> placed;
        if (batch_mode != mode::freshen) {
            placed.reserve(incoming.size());
            for (std::size_t i = 0; i < incoming.size(); ++i) {
                placed.append(false);
            }
        }
        http_response_headers staged;
        const auto emit = [&](http_response_header field) noexcept {
            const auto pos = staged.size();
            (void)staged.append_prepared_header(field);
            staged.record_known_header_index(field.known_bit_, pos);
        };
        for (std::size_t i = 0; i < original_size; ++i) {
            const auto& field = original->data()[i];
            if ((field.known_bit_ & discard_bits) != 0 || update.discards(field.name())) {
                continue;
            }
            if (const auto first = incoming.find_header_index(field.name(), field.known_bit_)) {
                if (batch_mode != mode::freshen && !placed.mutable_view()[*first]) {
                    staged.reserve(staged.size() + 1);
                    auto& src = incoming.data()[*first];
                    const auto transferred = src;
                    src.owned_ = false;
                    placed.mutable_view()[*first] = true;
                    emit(transferred);
                }
                continue;
            }
            const auto copy = staged.copy_header(field);
            const auto pos = staged.size();
            (void)staged.append_header(copy);
            staged.record_known_header_index(copy.known_bit_, pos);
        }
        std::size_t trailing = 0;
        for (std::size_t i = 0; i < incoming.size(); ++i) {
            if (batch_mode == mode::freshen || !placed.view()[i]) {
                ++trailing;
            }
        }
        if (const auto count = staged.size() + trailing; count > inline_capacity) {
            staged.reserve(count + additional_fields);
        }
        for (std::size_t i = 0; i < incoming.size(); ++i) {
            if (batch_mode == mode::freshen || !placed.view()[i]) {
                auto& src = incoming.data()[i];
                const auto transferred = src;
                src.owned_ = false;
                emit(transferred);
            }
        }
        return staged;
    }
};

void http_response_headers::apply_content_encoding_headers(std::string_view content_encoding, std::optional<std::size_t> encoded_body_size) {
    detail::validate_response_header_storage_size(std::string_view("Content-Encoding").size(), content_encoding.size());
    content_encoding = http_trim_ows(content_encoding);
    if (content_encoding.empty() || !detail::is_valid_http_content_encoding_field_value(content_encoding, http_field_list_role::sender)) {
        throw std::invalid_argument("invalid HTTP Content-Encoding header");
    }
    const auto current_etag = detail::http_response_header_state_access::known_header_value(*this, detail::response_header_etag);
    const bool etag_well_formed = is_valid_http_entity_tag(current_etag);
    auto removed_bits = detail::response_header_accept_ranges;
    if (!encoded_body_size) {
        removed_bits |= detail::response_header_content_length;
    }
    if (!etag_well_formed) {
        removed_bits |= detail::response_header_etag;
    }

    http_response_headers prepared;
    (void)prepared.append_prepared_header(make_header("Content-Encoding", content_encoding, detail::response_header_content_encoding));
    if (etag_well_formed && !detail::http_is_weak_etag(current_etag)) {
        auto weak = make_uninitialized_header("ETag", current_etag.size() + 2U, detail::response_header_etag);
        auto* const out = detail::http_response_header_access::value_begin(weak);
        out[0] = 'W';
        out[1] = '/';
        std::memcpy(out + 2, current_etag.data(), current_etag.size());
        (void)prepared.append_prepared_header(weak);
    }
    if (encoded_body_size) {
        std::array<char, max_decimal_size> digits;
        (void)prepared.append_prepared_header(make_header("Content-Length", format_decimal(digits, *encoded_body_size), detail::response_header_content_length));
    }
    batch_builder::commit_prepared(*this, prepared, [removed_bits](const http_response_header& field) noexcept {
        return (field.known_bit_ & removed_bits) != 0 || (field.known_bit_ == 0 && detail::http_digest_field(field.name()) != detail::http_digest_scope::none);
    });
}

void http_response_headers::transfer_from_impl(const http_response_headers& source, http_response_header_transfer mode, http_response_headers* donor) {
    struct slot_mark final {
        bool consumed_{false};
        bool plural_{false};
        bool remove_{false};
    };
    const auto original_size = size();
    http_response_headers prepared;
    detail::http_header_descriptor_storage<std::size_t, inline_capacity> target_slots;
    detail::http_header_descriptor_storage<slot_mark> marks;
    std::size_t removed = 0;
    std::size_t additions = 0;
    const auto ensure_marks = [&]() -> std::span<slot_mark> {
        if (marks.size() == 0 && original_size != 0) {
            marks.reserve(original_size);
            for (std::size_t i = 0; i < original_size; ++i) {
                marks.append({});
            }
        }
        return marks.mutable_view();
    };
    if (mode == http_response_header_transfer::assign && (source.known_header_bits_ & detail::response_header_set_cookie) != 0 && (known_header_bits_ & detail::response_header_set_cookie) != 0) {
        const auto m = ensure_marks();
        for (std::size_t i = 0; i < original_size; ++i) {
            if (data()[i].known_bit_ == detail::response_header_set_cookie && !m[i].remove_) {
                m[i].remove_ = true;
                ++removed;
            }
        }
    }

    const auto* const original = data();
    for (std::size_t src_idx = 0; src_idx < source.size(); ++src_idx) {
        const auto& src = source.data()[src_idx];
        const auto bit = src.known_bit_;
        if (mode == http_response_header_transfer::assign && bit == detail::response_header_content_type) {
            continue;
        }
        std::size_t target_slot = original_size;
        if (const auto first = find_header_index(src.name(), bit)) {
            if (bit == detail::response_header_set_cookie) {
                if (mode != http_response_header_transfer::assign) {
                    const auto name = detail::set_cookie_name(src.value());
                    if (const auto* match = find_set_cookie_header(name)) {
                        const auto index = static_cast<std::size_t>(match - original);
                        // A single setter replaces in place. A batch must keep
                        // its own order even if matching slots are reversed.
                        const bool replace = !src.received_ && source.find_header_index(src.name(), bit) == src_idx &&
                            std::none_of(&src + 1, source.data() + source.size(), [bit](const auto& field) {
                            return field.known_bit_ == bit;
                        });
                        if (replace) {
                            target_slot = index;
                        }
                        const auto m = ensure_marks();
                        for (auto i = index + (replace ? 1U : 0U); i < original_size; ++i) {
                            if (!m[i].remove_ && original[i].known_bit_ == bit && detail::set_cookie_name(original[i].value()) == name) {
                                m[i].remove_ = true;
                                ++removed;
                            }
                        }
                    } else {
                        ensure_marks()[*first].plural_ = true;
                    }
                }
            } else if (!src.append_) {
                if (mode == http_response_header_transfer::merge) {
                    continue;
                }
                if (original[*first].append_) {
                    const auto m = ensure_marks();
                    for (std::size_t i = *first + 1; i < original_size; ++i) {
                        if (!m[i].remove_ && detail::response_header_matches(original[i], src.name(), bit)) {
                            m[i].remove_ = true;
                            ++removed;
                        }
                    }
                }
                target_slot = *first;
            } else {
                const auto m = ensure_marks();
                const auto limit = original[*first].append_ ? original_size : *first + 1;
                bool paired = false;
                for (std::size_t i = *first; i < limit; ++i) {
                    if (!m[i].consumed_ && original[i].value() == src.value() && detail::response_header_matches(original[i], src.name(), bit)) {
                        m[i].consumed_ = true;
                        paired = true;
                        break;
                    }
                }
                if (paired) {
                    continue;
                }
                if (bit == 0 || bit == detail::response_header_content_encoding) {
                    detail::require_appendable_header(detail::classify_http_field_name(src.name()), *this, src.value(), detail::http_response_header_access::field_role(src));
                }
                m[*first].plural_ = true;
            }
        }

        target_slots.append(target_slot);
        http_response_header field = donor != nullptr ? std::exchange(donor->data()[src_idx], http_response_header{}) : copy_header(src);
        field.append_ |= bit == detail::response_header_set_cookie;
        (void)prepared.append_header(field);
        if (target_slot == original_size) {
            ++additions;
        }
    }

    if (prepared.empty() && removed == 0) {
        return;
    }
    const auto kept = original_size - removed;
    if (additions > heap_.max_size() - kept) {
        throw std::length_error("HTTP response header table is too large");
    }
    reserve(kept + additions);

    // Non-throwing publication.
    const auto slots = target_slots.view();
    for (std::size_t i = 0; i < prepared.size(); ++i) {
        if (slots[i] < original_size) {
            auto& current = data()[slots[i]];
            release_header(current);
            current = prepared.data()[i];
        }
    }
    if (marks.size() != 0) {
        const auto m = marks.view();
        auto* const first = data();
        erase_headers_if(first, [first, m](http_response_header& field) noexcept {
            const auto& mark = m[static_cast<std::size_t>(&field - first)];
            field.append_ |= mark.plural_;
            return mark.remove_;
        });
    }
    for (std::size_t i = 0; i < prepared.size(); ++i) {
        if (slots[i] == original_size) {
            const auto pos = size();
            (void)append_prepared_header(prepared.data()[i]);
            record_known_header_index(prepared.data()[i].known_bit_, pos);
        }
    }
    prepared.truncate(prepared.mutable_begin());
}

void http_response_headers::transfer_from(const http_response_headers& source, http_response_header_transfer mode) {
    switch (mode) {
        case http_response_header_transfer::merge:
        case http_response_header_transfer::assign:
        case http_response_header_transfer::apply:
            break;
        default:
            throw std::invalid_argument("invalid HTTP response header transfer mode");
    }
    if (this == &source || source.empty()) {
        return;
    }
    transfer_from_impl(source, mode, nullptr);
}

bool detail::http_response_header_batch_access::field_update::discards(std::string_view name) const noexcept {
    return std::ranges::any_of(discard_names_, [name](std::string_view discarded) noexcept {
        return http_ascii_equals_ignore_case(name, discarded);
    });
}

void detail::http_response_header_batch_access::set_content_type(http_response& response, http_content_type content_type) {
    auto& headers = response.headers_;
    if ((headers.known_header_bits_ & detail::response_header_content_type) == 0) {
        const auto index = headers.size();
        (void)headers.append_header(detail::static_content_type_header(content_type));
        headers.record_known_header_index(detail::response_header_content_type, index);
    }
}

void detail::http_response_header_batch_access::set_plain_text(http_response& response) {
    static constexpr auto nosniff_header = detail::static_response_header("X-Content-Type-Options", "X-Content-Type-Optionsnosniff", 0);
    auto& headers = response.headers_;
    if (headers.empty()) {
        (void)headers.append_prepared_header(detail::content_type_headers[0]);
        (void)headers.append_prepared_header(nosniff_header);
        headers.record_known_header_index(detail::response_header_content_type, 0);
        return;
    }
    if ((headers.known_header_bits_ & detail::response_header_content_type) == 0) {
        const auto index = headers.size();
        (void)headers.append_header(detail::content_type_headers[0]);
        headers.record_known_header_index(detail::response_header_content_type, index);
    }
    if (!headers.find_header_index("X-Content-Type-Options", 0)) {
        (void)headers.append_header(nosniff_header);
    }
}

void detail::http_response_header_batch_access::set_known(http_response& response, std::span<const known_field> fields) {
    http_response_headers::batch_builder::set_known(response.headers_, fields);
}

void detail::http_response_header_batch_access::apply_owned(http_response& response, http_response_headers source) {
    auto& headers = response.headers_;
    if (headers.empty()) {
        headers.commit(std::move(source));
        return;
    }
    if (!source.empty()) {
        headers.transfer_from_impl(source, http_response_header_transfer::apply, &source);
    }
}

bool detail::http_response_header_batch_access::prepare(http_response& response, const http_request& request, bool streaming) {
    const auto method = request.known_method();
    const auto version = request.protocol_version();
    const bool binary = version == http_protocol_version::http2 || version == http_protocol_version::http3;
    if ((method == http_known_method::connect && response.status().is_successful()) ||
        (binary ? !valid_http_binary_response_control(response) : !http1_final_response_control_plan(response))) {
        return false;
    }
    const auto plan = plan_buffered_http_response_write(method, response);
    const auto fields = !streaming ? plan_framed_buffered_response_fields(plan.body_plan(), plan.content_length(), response)
        : binary                   ? plan_framed_streaming_response_fields(plan.body_plan(), response)
                                   : plan_http1_streaming_response_fields(plan.body_plan(), response);
    if (!fields || !has_required_response_fields(response, fields->content_length(), method)) {
        return false;
    }
    // Charge the fields the writer emits, including generated Date and framing.
    // The codec still owns negotiated peer limits and connection persistence.
    http_field_section_budget budget;
    if (!budget.add(binary ? 32 + std::string_view(":status").size() + 3 : http1_status_line_size(http_reason_phrase(response.status())) + 2)) {
        return false;
    }
    const auto charge = [&budget, binary](std::size_t name, std::size_t value) noexcept {
        return budget.add_field(name, value) && (!binary || budget.add(32 - http_field_line_overhead));
    };
    const auto bits = response_known_header_bits(response);
    const bool chunked = streaming && version == http_protocol_version::http11 && !plan.body_plan().body_suppressed() && !fields->streaming_content_length();
    for (const auto& field : response.headers_) {
        const auto bit = http_response_header_access::known_bit(field);
        if (bit == response_header_content_length || bit == response_header_transfer_encoding) {
            continue;
        }
        if (bit == response_header_trailer && !binary && !chunked) {
            if (!streaming && !http_trim_ows(field.value()).empty()) {
                return false;
            }
            continue;
        }
        if (!charge(field.name().size(), field.value().size())) {
            return false;
        }
    }
    if (!(bits & response_header_date) && !charge(std::string_view("Date").size(), std::string_view("Thu, 01 Jan 1970 00:00:00 GMT").size())) {
        return false;
    }
    if (chunked) {
        if (!charge(std::string_view("Transfer-Encoding").size(), std::string_view("chunked").size())) {
            return false;
        }
    } else if (const auto length = fields->content_length(); length && !charge(std::string_view("Content-Length").size(), decimal_size(*length))) {
        return false;
    }
    response.headers_.validated_status_ = response.status().value();
    return true;
}

void detail::http_response_header_batch_access::apply_fields(http_response& response, const http_header_range_view& fields, std::size_t additional_fields) {
    using builder = http_response_headers::batch_builder;
    auto& headers = response.headers_;
    if (fields.size() == 1 && !fields[0].forwarded()) {
        headers.header(fields[0].name(), fields[0].value());
        return;
    }
    auto staged = builder::build(headers.empty() ? nullptr : &headers, {fields}, builder::mode::apply, additional_fields);
    headers.commit(std::move(staged));
}

http_response_headers detail::http_response_header_batch_access::forwarded_fields(const http_response_headers& downstream, std::span<const http_header_view> fields) {
    using builder = http_response_headers::batch_builder;
    return builder::build(&downstream, {fields}, builder::mode::forward);
}

void detail::http_response_header_batch_access::freshen(editable_http_headers target, const field_update& update) {
    if (update.fields_.empty()) {
        target.remove_if([&update](std::string_view name) noexcept {
            return update.discards(name);
        });
        return;
    }
    using builder = http_response_headers::batch_builder;
    if (auto* const block = std::get_if<http_response_headers*>(&target.target_)) {
        auto staged = builder::build(*block, update, builder::mode::freshen);
        (*block)->commit(std::move(staged));
        return;
    }

    auto& stored = *std::get<std::vector<http_header>*>(target.target_);
    std::vector<http_header> incoming;
    incoming.reserve(update.fields_.size());
    for (const auto& field : update.fields_) {
        incoming.emplace_back(field);
    }
    const auto displaced = [&](const http_header& field) noexcept {
        const auto name = field.name();
        return update.discards(name) || std::ranges::any_of(incoming, [name](const http_header& replacement) noexcept {
            return http_ascii_equals_ignore_case(name, replacement.name());
        });
    };
    if (incoming.size() > stored.capacity() - stored.size()) {
        const auto keep = stored.size() - static_cast<std::size_t>(std::ranges::count_if(stored, displaced));
        if (keep == 0) {
            stored.swap(incoming);
            return;
        }
        if (incoming.size() > stored.max_size() - keep) {
            throw std::length_error("HTTP header vector transaction exceeds max_size");
        }
        stored.reserve(keep + incoming.size());
    }
    std::erase_if(stored, displaced);
    for (auto& field : incoming) {
        stored.push_back(std::move(field));
    }
}

void merge_http_vary_tokens(editable_http_headers headers, argument_list<std::string_view> tokens) {
    detail::http_header_descriptor_storage<std::string_view, 8> requested;
    bool wildcard = false;
    for (const auto token : tokens) {
        const auto trimmed = http_trim_ows(token);
        if (trimmed.empty()) {
            continue;
        }
        if (!is_valid_http_header_name(trimmed)) {
            throw std::invalid_argument("Vary token must be a valid HTTP field name");
        }
        if (trimmed == "*") {
            wildcard = true;
        } else if (!wildcard && std::ranges::none_of(requested.view(), [trimmed](std::string_view name) noexcept {
            return http_ascii_equals_ignore_case(name, trimmed);
        })) {
            requested.append(trimmed);
        }
    }
    const auto fields = headers.headers();
    if (wildcard) {
        const auto vary = find_unique_http_header(fields, "Vary");
        if (vary.status_ != unique_lookup_status::found || vary.value_ != "*") {
            headers.set("Vary", "*");
        }
        return;
    }
    auto missing = requested.mutable_view();
    if (missing.empty()) {
        return;
    }

    std::size_t remaining = missing.size();
    std::optional<std::string_view> first;
    bool repeated = false;
    detail::http_field_list_text combined;
    // A rewritten Vary is newly generated: retain the members in order,
    // not the empty slots tolerated on receipt (RFC 9110 §5.6.1).
    const auto append_line = [&combined](std::string_view line) {
        detail::http_visit_comma_separated_tokens(line, [&combined](std::string_view member) {
            combined.append_member(member);
            return true;
        });
    };
    for (const auto field : fields) {
        if (!http_ascii_equals_ignore_case(field.name(), "Vary")) {
            continue;
        }
        const auto listed = http_trim_ows(field.value());
        if (!wildcard) {
            detail::http_visit_comma_separated_tokens(listed, [&](std::string_view member) noexcept {
                if (member == "*") {
                    wildcard = true;
                    return false;
                }
                for (auto& name : missing) {
                    if (http_ascii_equals_ignore_case(name, member)) {
                        name = {};
                        --remaining;
                        break;
                    }
                }
                return true;
            });
        }
        if (!first) {
            first = listed;
            continue;
        }
        if (wildcard) {
            headers.set("Vary", "*");
            return;
        }
        if (!repeated) {
            append_line(*first);
        }
        repeated = true;
        append_line(listed);
    }
    if (!repeated) {
        if (wildcard || remaining == 0) {
            return;
        }
        if (first && !first->empty()) {
            append_line(*first);
        } else if (missing.size() == 1) {
            headers.set("Vary", missing.front());
            return;
        }
    }
    for (const auto name : missing) {
        if (!name.empty()) {
            combined.append_member(name);
        }
    }
    headers.set("Vary", combined.view());
}

void merge_http_vary_token(editable_http_headers headers, std::string_view token) {
    merge_http_vary_tokens(headers, std::span<const std::string_view>(&token, 1));
}

void http_response_headers::add_vary_token(std::string_view token) {
    merge_http_vary_token(*this, token);
}

namespace detail {

bool http_connection_option_conflicts_with_managed_field(std::string_view option) noexcept {
    const auto& field = classify_http_field_name(option);
    switch (field.kind_) {
        case http_field_kind::other:
            // Routing, integrity and origin authentication fields are not
            // connection options (RFC 9110 §§7.6.1, 7.6.3, 11.6; RFC 9530 §§2–4).
            if (http_ascii_equals_ignore_case(option, "X-Forwarded-Host") || field.name_ == "www-authenticate" || field.name_ == "content-disposition" ||
                http_digest_field(option) != http_digest_scope::none) {
                return true;
            }
            break;
        case http_field_kind::connection:
        case http_field_kind::upgrade:
        case http_field_kind::sec_websocket_extensions:
        case http_field_kind::te:
        case http_field_kind::proxy_authorization:
        case http_field_kind::proxy_authentication_info:
            return false;
        case http_field_kind::via:
        case http_field_kind::alt_svc:
        case http_field_kind::alt_used:
        case http_field_kind::early_data:
        case http_field_kind::etag:
        case http_field_kind::from:
        case http_field_kind::last_modified:
        case http_field_kind::link:
        case http_field_kind::authentication_info:
        case http_field_kind::forwarded:
        case http_field_kind::x_forwarded_for:
        case http_field_kind::x_forwarded_proto:
        case http_field_kind::accept:
        case http_field_kind::accept_charset:
        case http_field_kind::accept_encoding:
        case http_field_kind::accept_language:
        case http_field_kind::accept_patch:
        case http_field_kind::accept_query:
        case http_field_kind::cache_control:
        case http_field_kind::cdn_cache_control:
        case http_field_kind::content_digest:
        case http_field_kind::priority:
        case http_field_kind::repr_digest:
        case http_field_kind::want_content_digest:
        case http_field_kind::want_repr_digest:
        case http_field_kind::date:
        case http_field_kind::max_forwards:
        case http_field_kind::access_control_request_headers:
        case http_field_kind::access_control_request_method:
        case http_field_kind::authorization:
        case http_field_kind::capsule_protocol:
        case http_field_kind::content_language:
        case http_field_kind::content_location:
        case http_field_kind::content_range:
        case http_field_kind::referer:
        case http_field_kind::content_encoding:
        case http_field_kind::content_length:
        case http_field_kind::content_type:
        case http_field_kind::transfer_encoding:
        case http_field_kind::cookie:
        case http_field_kind::expect:
        case http_field_kind::host:
        case http_field_kind::if_match:
        case http_field_kind::if_modified_since:
        case http_field_kind::if_none_match:
        case http_field_kind::if_range:
        case http_field_kind::if_unmodified_since:
        case http_field_kind::origin:
        case http_field_kind::range:
        case http_field_kind::sec_websocket_key:
        case http_field_kind::sec_websocket_protocol:
        case http_field_kind::sec_websocket_version:
        case http_field_kind::user_agent:
        case http_field_kind::trailer:
            return true;
    }
    const auto known_bit = field.response_bit_;
    return (known_bit & ~(response_header_connection | response_header_upgrade | response_header_keep_alive | response_header_proxy_connection)) != 0;
}

http_field_list_parse_status http_connection_options::parse_field(std::string_view field_value, http_connection_field_role role) noexcept {
    auto parsed_bits = state_;
    const auto status = http_visit_token_list(field_value, role == http_connection_field_role::sender ? http_field_list_role::sender : http_field_list_role::recipient, [&parsed_bits, role](std::string_view option) noexcept {
        if (role == http_connection_field_role::sender ? http_connection_option_conflicts_with_managed_field(option) : http_connection_option_names_protected_field(option, role)) {
            return false;
        }
        if (http_ascii_equals_ignore_case(option, "close")) {
            parsed_bits |= bit(http_connection_option::close);
        } else if (http_ascii_equals_ignore_case(option, http_connection_keep_alive_option)) {
            parsed_bits |= bit(http_connection_option::keep_alive);
        } else if (http_ascii_equals_ignore_case(option, http_connection_upgrade_option)) {
            parsed_bits |= bit(http_connection_option::upgrade);
        } else if (http_ascii_equals_ignore_case(option, "TE")) {
            parsed_bits |= bit(http_connection_option::te);
        } else if (role == http_connection_field_role::sender && http_ascii_equals_ignore_case(option, "Proxy-Connection")) {
            parsed_bits |= bit(http_connection_option::proxy_connection);
        }
        return true;
    });
    if (status == http_field_list_parse_status::ok) {
        state_ = static_cast<std::uint8_t>(parsed_bits | field_present_bit);
    }
    return status;
}

}  // namespace detail

}  // namespace ruvia
