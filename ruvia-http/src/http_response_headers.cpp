#include "ruvia/http_response_headers.h"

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
#include <string_view>
#include <utility>
#include <vector>

#include "http_connection_fields.h"
#include "http_content_range_wire.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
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
    if (known_bit != 0 && known_bit != response_header_upgrade && response_known_header_slot(known_bit) == response_known_header_count) {
        throw std::logic_error("static response header requires one known header bit");
    }
    return http_response_header_access::make(bytes_value, static_cast<std::uint32_t>(name.size()), static_cast<std::uint32_t>(n - 1 - name.size()), known_bit, false);
}

template <std::size_t... sizes>
[[nodiscard]] consteval auto static_response_headers(std::string_view name, std::uint32_t known_bit, const char (&... bytes_values)[sizes]) {
    return std::array{static_response_header(name, bytes_values, known_bit)...};
}

[[nodiscard]] inline std::optional<http_response_header> find_static_response_header(std::span<const http_response_header> headers, std::string_view value) noexcept {
    for (const auto& header_value : headers) {
        if (header_value.value() == value) {
            return header_value;
        }
    }
    return std::nullopt;
}

inline constexpr auto content_type_headers = static_response_headers("Content-Type", response_header_content_type, "Content-Typetext/plain; charset=UTF-8", "Content-Typeapplication/json", "Content-Typetext/html; charset=UTF-8", "Content-Typetext/plain; charset=utf-8", "Content-Typeapplication/json; charset=utf-8", "Content-Typetext/html; charset=utf-8", "Content-Typetext/css; charset=utf-8", "Content-Typetext/javascript; charset=utf-8", "Content-Typetext/event-stream", "Content-Typeimage/png", "Content-Typeimage/jpeg", "Content-Typeimage/gif", "Content-Typeimage/svg+xml", "Content-Typeapplication/wasm", "Content-Typeapplication/octet-stream", "Content-Typeapplication/problem+json", "Content-Typeimage/apng", "Content-Typeimage/avif", "Content-Typeimage/webp", "Content-Typeimage/bmp", "Content-Typeimage/vnd.microsoft.icon", "Content-Typefont/woff", "Content-Typefont/woff2", "Content-Typefont/ttf", "Content-Typefont/otf", "Content-Typeapplication/vnd.ms-fontobject", "Content-Typetext/xml; charset=utf-8", "Content-Typeapplication/manifest+json; charset=utf-8");

[[nodiscard]] inline http_response_header static_content_type_header(http_content_type type) {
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

[[nodiscard]] inline std::optional<http_response_header> builtin_static_response_header(std::uint32_t known_bit, std::string_view value) noexcept {
    switch (known_bit) {
        case response_header_content_type:
            return find_static_response_header(content_type_headers, value);
        case response_header_connection: {
            static constexpr auto headers = static_response_headers("Connection", response_header_connection, "Connectionclose", "Connectionkeep-alive", "ConnectionUpgrade");
            return find_static_response_header(headers, value);
        }
        case response_header_accept_ranges: {
            static constexpr auto headers = static_response_headers("Accept-Ranges", response_header_accept_ranges, "Accept-Rangesbytes");
            return find_static_response_header(headers, value);
        }
        case response_header_content_encoding: {
            static constexpr auto headers = static_response_headers("Content-Encoding", response_header_content_encoding, "Content-Encodinggzip", "Content-Encodingbr", "Content-Encodingzstd", "Content-Encodingdeflate");
            return find_static_response_header(headers, value);
        }
        case response_header_transfer_encoding: {
            static constexpr auto headers = static_response_headers("Transfer-Encoding", response_header_transfer_encoding, "Transfer-Encodingchunked");
            return find_static_response_header(headers, value);
        }
        case response_header_cache_control: {
            static constexpr auto headers = static_response_headers("Cache-Control", response_header_cache_control, "Cache-Controlno-store", "Cache-Controlno-cache", "Cache-Controlprivate");
            return find_static_response_header(headers, value);
        }
        case response_header_vary: {
            static constexpr auto headers = static_response_headers("Vary", response_header_vary, "Vary*", "VaryAccept-Encoding", "VaryOrigin", "VaryAccess-Control-Request-Headers", "VaryAccess-Control-Request-Method");
            return find_static_response_header(headers, value);
        }
        case response_header_access_control_allow_origin: {
            static constexpr auto headers = static_response_headers("Access-Control-Allow-Origin", response_header_access_control_allow_origin, "Access-Control-Allow-Origin*");
            return find_static_response_header(headers, value);
        }
        case response_header_access_control_allow_credentials: {
            static constexpr auto headers = static_response_headers("Access-Control-Allow-Credentials", response_header_access_control_allow_credentials, "Access-Control-Allow-Credentialstrue");
            return find_static_response_header(headers, value);
        }
        case response_header_access_control_allow_methods: {
            static constexpr auto headers = static_response_headers("Access-Control-Allow-Methods", response_header_access_control_allow_methods, "Access-Control-Allow-MethodsGET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
            return find_static_response_header(headers, value);
        }
        case response_header_upgrade: {
            static constexpr auto headers = static_response_headers("Upgrade", response_header_upgrade, "Upgradewebsocket", "Upgradeconnect-udp");
            return find_static_response_header(headers, value);
        }
        default:
            return std::nullopt;
    }
}

[[nodiscard]] inline std::optional<http_response_header> builtin_static_custom_response_header(std::string_view name, std::string_view value) noexcept {
    switch (name.size()) {
        case std::string_view("Retry-After").size():
            if (name == "Retry-After") {
                static constexpr auto headers = static_response_headers("Retry-After", 0, "Retry-After1");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("X-Frame-Options").size():
            if (name == "X-Frame-Options") {
                static constexpr auto headers = static_response_headers("X-Frame-Options", 0, "X-Frame-OptionsDENY", "X-Frame-OptionsSAMEORIGIN");
                return find_static_response_header(headers, value);
            }
            if (name == "Referrer-Policy") {
                static constexpr auto headers = static_response_headers("Referrer-Policy", 0, "Referrer-Policystrict-origin-when-cross-origin", "Referrer-Policyno-referrer");
                return find_static_response_header(headers, value);
            }
            if (name == "Accept-Encoding") {
                static constexpr auto headers = static_response_headers("Accept-Encoding", 0, "Accept-Encodinggzip, deflate, br, zstd", "Accept-Encodingidentity");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("X-XSS-Protection").size():
            if (name == "X-XSS-Protection") {
                static constexpr auto headers = static_response_headers("X-XSS-Protection", 0, "X-XSS-Protection0");
                return find_static_response_header(headers, value);
            }
            if (name == "Capsule-Protocol") {
                static constexpr auto headers = static_response_headers("Capsule-Protocol", 0, "Capsule-Protocol?1");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("X-RateLimit-Reset").size():
            if (name == "X-RateLimit-Reset") {
                static constexpr auto headers = static_response_headers("X-RateLimit-Reset", 0, "X-RateLimit-Reset1");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("Permissions-Policy").size():
            if (name == "Permissions-Policy") {
                static constexpr auto headers = static_response_headers("Permissions-Policy", 0, "Permissions-Policygeolocation=(), microphone=(), camera=()");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("X-RateLimit-Remaining").size():
            if (name == "X-RateLimit-Remaining") {
                static constexpr auto headers = static_response_headers("X-RateLimit-Remaining", 0, "X-RateLimit-Remaining0");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("X-Content-Type-Options").size():
            if (name == "X-Content-Type-Options") {
                static constexpr auto headers = static_response_headers("X-Content-Type-Options", 0, "X-Content-Type-Optionsnosniff");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("Content-Security-Policy").size():
            if (name == "Content-Security-Policy") {
                static constexpr auto headers = static_response_headers("Content-Security-Policy", 0, "Content-Security-Policydefault-src 'self'", "Content-Security-Policydefault-src 'none'");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        case std::string_view("Strict-Transport-Security").size():
            if (name == "Strict-Transport-Security") {
                static constexpr auto headers = static_response_headers("Strict-Transport-Security", 0, "Strict-Transport-Securitymax-age=31536000; includeSubDomains");
                return find_static_response_header(headers, value);
            }
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {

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
    return spilled_ ? heap_.data() : inline_.data();
}

const http_response_header* http_response_headers::data() const noexcept {
    return spilled_ ? heap_.data() : inline_.data();
}

void http_response_headers::clear() noexcept {
    auto* items = data();
    const auto count = size();
    for (std::size_t i = 0; i < count; ++i) {
        release_header(items[i]);
    }
    if (spilled_) {
        heap_.clear();
    }
    size_ = 0;
}

void http_response_headers::move_from(http_response_headers&& other) noexcept {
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
        return detail::builtin_static_custom_response_header(name, value);
    }
    auto header_value = detail::builtin_static_response_header(known_bit, value);
    if (!header_value || header_value->name() != name) {
        return std::nullopt;
    }
    return header_value;
}

void http_response_headers::release_header(http_response_header& header_value) noexcept {
    const char* const bytes = std::exchange(header_value.bytes_, nullptr);
    const bool owned = std::exchange(header_value.owned_, false);
    header_value.name_size_ = 0;
    header_value.value_size_ = 0;
    header_value.known_bit_ = 0;
    header_value.append_ = false;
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

http_response_header& http_response_headers::append_header(http_response_header header_value) {
    // Keep freshly allocated text owned until its descriptor is published.
    std::unique_ptr<const char[]> pending(header_value.owned_ ? header_value.bytes_ : nullptr);
    reserve(size() + 1);
    auto& appended = append_prepared_header(header_value);
    (void)pending.release();
    return appended;
}

http_response_header& http_response_headers::assign_uninitialized_value(http_response_header& header_value, std::string_view name, std::size_t value_size, std::uint32_t known_bit) {
    const auto stored_size = static_cast<std::size_t>(header_value.name_size_) + header_value.value_size_;
    if (header_value.owned_ && header_value.bytes_ != nullptr && name.size() <= stored_size && value_size == stored_size - name.size() && !detail::response_header_storage_overlaps(header_value, name)) {
        auto* const bytes_value = const_cast<char*>(header_value.bytes_);
        std::memcpy(bytes_value, name.data(), name.size());
        header_value.name_size_ = static_cast<std::uint32_t>(name.size());
        header_value.value_size_ = static_cast<std::uint32_t>(value_size);
        header_value.known_bit_ = known_bit;
        header_value.append_ = false;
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
        const auto separator_size = count == 0 ? std::size_t{0} : std::size_t{2};
        detail::validate_response_header_storage_size(std::string_view("Allow").size() + size, separator_size);
        size += separator_size;
        detail::validate_response_header_storage_size(std::string_view("Allow").size() + size, token_size);
        size += token_size;
        ++count;
    };
    for (std::size_t i = 0; i < allow_header_method_slots; ++i) {
        if ((method_mask & (1U << i)) == 0) {
            continue;
        }
        add_method(known_http_method_token(static_cast<http_known_method>(i)).size());
    }
    for (const auto token : extension_methods) {
        add_method(token.size());
    }
    return size;
}

void write_allow_header_value(http_response_header& header_value, std::uint32_t method_mask, std::span<const std::string_view> extension_methods) {
    detail::http_raw_wire_sink sink(detail::http_response_header_access::value_begin(header_value));
    bool first = true;
    for (std::size_t i = 0; i < allow_header_method_slots; ++i) {
        if ((method_mask & (1U << i)) == 0) {
            continue;
        }
        if (!first) {
            sink.append(", ");
        }
        first = false;
        sink.append(known_http_method_token(static_cast<http_known_method>(i)));
    }
    for (const auto token : extension_methods) {
        if (!first) {
            sink.append(", ");
        }
        first = false;
        sink.append(token);
    }
    if (sink.position() != detail::http_response_header_access::value_end(header_value)) {
        throw std::logic_error("failed to format HTTP Allow header");
    }
}

}  // namespace

struct http_response_headers::set_cookie_storage_key final {
    std::string_view wire_prefix_{};
    std::string_view name_;
    std::string_view path_;  // Empty selects the default path.
    std::string_view domain_;
    bool partitioned_;

    [[nodiscard]] bool matches(std::string_view value) const noexcept {
        // Stored field values have no leading OWS. Reject unrelated names
        // before parsing attributes; the parser handles OWS before '='.
        if (!value.starts_with(wire_prefix_) || !value.substr(wire_prefix_.size()).starts_with(name_)) {
            return false;
        }
        const auto parsed = parse_set_cookie(value);
        return parsed && parsed->name().size() == wire_prefix_.size() + name_.size() && parsed->has(http_set_cookie_attribute::partitioned) == partitioned_ && parsed->path() == path_ && http_ascii_equals_ignore_case(parsed->domain(), domain_);
    }
};

void http_response_headers::allow_methods(std::uint32_t method_mask, argument_list<std::string_view> extension_methods_list) {
    const auto extension_methods = extension_methods_list.span();
    const auto value_size = allow_header_value_size(method_mask, extension_methods);
    for (const auto token : extension_methods) {
        if (!is_valid_http_method_token(token)) {
            throw std::invalid_argument("invalid HTTP Allow method");
        }
    }
    if (!extension_methods.empty()) {
        if (const auto index = find_header_index("Allow", detail::response_header_allow)) {
            auto& retained = data()[*index];
            bool borrows_allow = false;
            const auto overlaps_retained = [&](std::string_view token) noexcept {
                if (!retained.append_) {
                    return detail::response_header_storage_overlaps(retained, token);
                }
                for (const auto& existing : *this) {
                    if (detail::http_response_header_access::known_bit(existing) == detail::response_header_allow && detail::response_header_storage_overlaps(existing, token)) {
                        return true;
                    }
                }
                return false;
            };
            for (const auto token : extension_methods) {
                if (overlaps_retained(token)) {
                    borrows_allow = true;
                    break;
                }
            }
            if (borrows_allow) {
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

void http_response_headers::set_cookie(const set_cookie_plan& plan) {
    // RFC 6265 section 5.2.4 treats an omitted or non-absolute Path as
    // the default-path. Keep the wire value, but look up its parsed scope.
    const bool has_path = plan.path().starts_with('/');
    auto* retained = find_set_cookie_header({
        .wire_prefix_ = plan.wire_prefix(),
        .name_ = plan.name(),
        .path_ = has_path ? plan.path() : std::string_view{},
        .domain_ = plan.domain(),
        .partitioned_ = plan.partitioned_,
    });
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
    retained->append_ = true;
}

http_response_header* http_response_headers::find_set_cookie_header(std::string_view value) noexcept {
    if ((known_header_bits_ & detail::response_header_set_cookie) == 0) {
        return nullptr;
    }
    const auto parsed = parse_set_cookie(value);
    if (!parsed || !is_valid_http_header_name(parsed->name())) {
        return nullptr;
    }
    return find_set_cookie_header({
        .name_ = parsed->name(),
        .path_ = parsed->path(),
        .domain_ = parsed->domain(),
        .partitioned_ = parsed->has(http_set_cookie_attribute::partitioned),
    });
}

http_response_header* http_response_headers::find_set_cookie_header(const set_cookie_storage_key& key) noexcept {
    if ((known_header_bits_ & detail::response_header_set_cookie) == 0) {
        return nullptr;
    }
    const auto slot = detail::response_known_header_slot(detail::response_header_set_cookie);
    const auto start = slot < known_header_indexes_.size() && known_header_indexes_[slot] > 0 ? static_cast<std::size_t>(known_header_indexes_[slot] - 1) : std::size_t{0};
    for (auto* header = mutable_begin() + start; header != mutable_end(); ++header) {
        if (detail::http_response_header_access::known_bit(*header) == detail::response_header_set_cookie && key.matches(header->value())) {
            return header;
        }
    }
    return nullptr;
}

namespace {

// Every insertion path validates one field line completely, so a serialized
// head only re-checks the rules that span several lines. Returns the field's
// known bit.
[[nodiscard]] std::uint32_t validate_response_header_field(std::string_view key, std::string_view value) {
    // Check the descriptor's representable storage before any grammar scan;
    // callers may provide a view over a bounded buffer with a hostile length.
    detail::validate_response_header_storage_size(key.size(), value.size());
    if (!is_valid_http_header_name(key)) {
        throw std::invalid_argument("invalid HTTP header name");
    }
    if (!is_valid_http_header_value(value)) {
        throw std::invalid_argument("invalid HTTP header value");
    }
    const auto field = detail::classify_http_field_name(key);
    const auto known_bit = field.response_bit_;
    const auto kind = field.kind_;
    detail::http_connection_options connection_options;
    http_upgrade_protocols upgrade_protocols;
    switch (detail::parse_http_response_control_field(kind, value, connection_options, upgrade_protocols)) {
        case detail::http_response_control_field_status::invalid_connection:
            throw std::invalid_argument("invalid HTTP Connection header");
        case detail::http_response_control_field_status::invalid_upgrade:
            throw std::invalid_argument("invalid HTTP Upgrade header");
        case detail::http_response_control_field_status::te_forbidden:
            throw std::invalid_argument("TE is not a response field");
        case detail::http_response_control_field_status::ok:
            break;
    }
    detail::response_field_state fields;
    if (detail::validate_response_field(kind, value, fields) != detail::response_field_status::ok) {
        throw std::invalid_argument("invalid HTTP response field value");
    }
    return known_bit;
}

[[nodiscard]] bool response_header_mode_appends(http_response_header_mode mode) {
    switch (mode) {
        case http_response_header_mode::replace:
            return false;
        case http_response_header_mode::append:
            return true;
    }
    throw std::invalid_argument("invalid HTTP response header mode");
}

// An owned descriptor already proves that its contiguous name and value fit.
[[nodiscard]] std::unique_ptr<char[]> copy_response_field_bytes(const http_response_header& field) {
    const auto size = field.name().size() + field.value().size();
    auto bytes = std::make_unique_for_overwrite<char[]>(size);
    std::memcpy(bytes.get(), field.name().data(), size);
    return bytes;
}

struct transfer_line final {
    const http_response_header* source_;
    std::size_t index_;
    std::unique_ptr<char[]> bytes_;
};

struct transfer_slot final {
    bool consumed_;
    bool plural_;
    bool remove_;
};

}  // namespace

http_response_headers http_response_headers::clone(std::size_t additional_headers) const {
    const auto existing = size();
    if (additional_headers > heap_.max_size() - existing) {
        throw std::length_error("HTTP response header table is too large");
    }
    http_response_headers copy;
    copy.reserve(existing + additional_headers);
    for (const auto& header_value : *this) {
        auto descriptor = header_value;
        if (descriptor.owned_) {
            descriptor.bytes_ = copy_response_field_bytes(header_value).release();
        }
        (void)copy.append_prepared_header(descriptor);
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
    // Reconstruction adopts the staged table without allocating; the move
    // leaves `staged` empty with its own resource and a cleared index.
    std::destroy_at(this);
    std::construct_at(this, std::move(staged));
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

    // A source contains either one replacement or only appended lines for
    // each name, and at most one cookie per storage key. Resolve every edit
    // against the original table, never against lines added by this transfer.
    const auto original = std::span<const http_response_header>(data(), size());
    detail::http_header_descriptor_storage<transfer_slot> slots;
    const auto original_slots = [&] {
        if (slots.size() == 0) {
            slots.reserve(original.size());
            for (std::size_t i = 0; i < original.size(); ++i) {
                slots.append({});
            }
        }
        return slots.mutable_view();
    };
    std::size_t removed = 0;
    const bool assign_cookies = mode == http_response_header_transfer::assign && (source.known_header_bits_ & detail::response_header_set_cookie) != 0;
    if (assign_cookies && (known_header_bits_ & detail::response_header_set_cookie) != 0) {
        const auto marks = original_slots();
        for (std::size_t i = 0; i < original.size(); ++i) {
            if (original[i].known_bit_ == detail::response_header_set_cookie) {
                marks[i].remove_ = true;
                ++removed;
            }
        }
    }

    // Only changed fields need staging. Keep the first edits inline even
    // when a large source has a short tail of unmatched occurrences.
    std::array<transfer_line, inline_capacity> local;
    std::unique_ptr<transfer_line[]> overflow;
    const auto edit_at = [&](std::size_t index) noexcept -> transfer_line& {
        return index < local.size() ? local[index] : overflow[index - local.size()];
    };
    std::size_t changes = 0;
    std::size_t additions = 0;
    for (const auto& field : source) {
        const auto bit = field.known_bit_;
        if (mode == http_response_header_transfer::assign && bit == detail::response_header_content_type) {
            continue;
        }
        const auto name = field.name();
        std::optional<std::size_t> replace;
        if (bit == detail::response_header_set_cookie) {
            if (!assign_cookies) {
                if (const auto* match = find_set_cookie_header(field.value())) {
                    replace = static_cast<std::size_t>(match - original.data());
                } else if (const auto first = find_header_index(name, bit)) {
                    original_slots()[*first].plural_ = true;
                }
            }
        } else if (const auto first = find_header_index(name, bit)) {
            if (field.append_) {
                // Pair each occurrence with one original line. Equal values
                // in later, newly appended lines cannot satisfy another one.
                const auto marks = original_slots();
                const auto limit = original[*first].append_ ? original.size() : *first + 1;
                auto i = *first;
                for (; i < limit; ++i) {
                    if (!marks[i].consumed_ && original[i].value() == field.value() && detail::response_header_matches(original[i], name, bit)) {
                        marks[i].consumed_ = true;
                        break;
                    }
                }
                if (i != limit) {
                    continue;
                }
                marks[*first].plural_ = true;
            } else if (mode == http_response_header_transfer::merge) {
                continue;
            } else {
                replace = *first;
                if (original[*first].append_) {
                    const auto marks = original_slots();
                    for (auto i = *first + 1; i < original.size(); ++i) {
                        if (detail::response_header_matches(original[i], name, bit)) {
                            marks[i].remove_ = true;
                            ++removed;
                        }
                    }
                }
            }
        }
        if (changes == local.size()) {
            overflow = std::make_unique_for_overwrite<transfer_line[]>(static_cast<std::size_t>(source.end() - &field));
        }
        auto& edit = edit_at(changes++);
        edit.source_ = &field;
        edit.index_ = replace.value_or(original.size());
        if (!replace) {
            ++additions;
        }
        // Matching names have equal lengths. An equal-sized owned assignment
        // needs only a nonthrowing copy, deferred until the entire batch fits.
        if (field.owned_ && !(replace && original[*replace].owned_ && original[*replace].value_size_ == field.value_size_)) {
            edit.bytes_ = copy_response_field_bytes(field);
        }
    }
    if (changes == 0) {
        return;
    }

    // Reserve last: a successful spill invalidates original and its iterators.
    // Replacements use original indices, so finish them before compacting.
    const auto append_index = original.size();
    reserve(append_index - removed + additions);
    const auto take = [](transfer_line& edit) noexcept {
        auto field = *edit.source_;
        field.append_ |= field.known_bit_ == detail::response_header_set_cookie;
        if (field.owned_) {
            field.bytes_ = edit.bytes_.release();
        }
        return field;
    };
    if (changes != additions) {
        for (std::size_t i = 0; i < changes; ++i) {
            auto& edit = edit_at(i);
            if (edit.index_ == append_index) {
                continue;
            }
            auto& current = data()[edit.index_];
            const auto& source_field = *edit.source_;
            if (source_field.owned_ && !edit.bytes_) {
                std::memcpy(const_cast<char*>(current.bytes_), source_field.bytes_, source_field.name().size() + source_field.value().size());
                current.append_ = current.known_bit_ == detail::response_header_set_cookie;
            } else {
                release_header(current);
                current = take(edit);
            }
        }
    }
    if (slots.size() != 0) {
        const auto marks = slots.view();
        auto* const first = data();
        erase_headers_if(first, [first, marks](http_response_header& field) noexcept {
            const auto& mark = marks[static_cast<std::size_t>(&field - first)];
            field.append_ |= mark.plural_;
            return mark.remove_;
        });
    }
    for (std::size_t i = 0; additions != 0; ++i) {
        auto& edit = edit_at(i);
        if (edit.index_ == append_index) {
            const auto index = size();
            const auto& appended = append_prepared_header(take(edit));
            record_known_header_index(appended.known_bit_, index);
            --additions;
        }
    }
}

void http_response_headers::record_known_header_index(std::uint32_t known_bit, std::size_t index) noexcept {
    if (known_bit == 0 || (known_header_bits_ & known_bit) != 0) {
        return;
    }
    known_header_bits_ |= known_bit;
    const auto slot = detail::response_known_header_slot(known_bit);
    if (slot >= known_header_indexes_.size()) {
        return;
    }
    // A slot holds the first occurrence's index + 1; 0 (unset) and -1 (index
    // beyond int16) both fall back to a scan.
    known_header_indexes_[slot] = index < static_cast<std::size_t>((std::numeric_limits<std::int16_t>::max)()) ? static_cast<std::int16_t>(index + 1) : std::int16_t{-1};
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

http_response_header& http_response_headers::prepare_header_value_storage(std::string_view key, std::size_t value_size, std::uint32_t known_bit) {
    return upsert_header(key, known_bit, [&](http_response_header* existing) -> http_response_header& {
        return existing != nullptr ? assign_uninitialized_value(*existing, key, value_size, known_bit) : append_header(make_uninitialized_header(key, value_size, known_bit));
    });
}

std::optional<std::string_view> http_response_headers::header(std::string_view name) const& noexcept {
    if (const auto index = find_header_index(name, detail::classify_response_header_name(name))) {
        return data()[*index].value();
    }
    return std::nullopt;
}

void http_response_headers::rebuild_known_header_index() noexcept {
    known_header_bits_ = 0;
    const auto* const first = data();
    const auto* const last = first + size();
    for (auto* cursor_value = first; cursor_value != last; ++cursor_value) {
        const auto known_bit = detail::http_response_header_access::known_bit(*cursor_value);
        if (known_bit != 0) {
            record_known_header_index(known_bit, static_cast<std::size_t>(cursor_value - first));
        }
    }
}

void http_response_headers::content_type(http_content_type type) {
    publish_header(detail::static_content_type_header(type));
}

void detail::http_response_default_headers_access::set_content_type(http_response& response, http_content_type content_type) {
    auto& headers = response.headers_;
    if ((headers.known_header_bits_ & detail::response_header_content_type) == 0) {
        const auto index = headers.size();
        (void)headers.append_header(detail::static_content_type_header(content_type));
        headers.record_known_header_index(detail::response_header_content_type, index);
    }
}

void detail::http_response_default_headers_access::set_plain_text(http_response& response) {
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

void http_response_headers::header(std::string_view key, std::string_view value, http_response_header_mode mode) {
    const auto known_bit = validate_response_header_field(key, value);
    if (response_header_mode_appends(mode)) {
        if (detail::response_header_append_forbidden(known_bit)) {
            throw std::invalid_argument("HTTP response header cannot be appended");
        }
        if (known_bit == detail::response_header_set_cookie) {
            key = "Set-Cookie";
            if (auto* retained = find_set_cookie_header(value)) {
                assign(*retained, key, value, known_bit);
                retained->append_ = true;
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

void http_response_headers::remove_header(std::string_view key) {
    detail::validate_response_header_storage_size(key.size(), 0);
    if (!is_valid_http_header_name(key)) {
        throw std::invalid_argument("invalid HTTP header name");
    }
    (void)remove_header_validated(key, detail::classify_response_header_name(key));
}

void http_response_headers::append_occurrence(http_response_header prepared) {
    const auto first = find_header_index(prepared.name(), prepared.known_bit_);
    const auto index = size();
    prepared.append_ = true;
    (void)append_header(prepared);
    // Mark the retained line only after publication. A failed append cannot
    // change its merge rule, and table growth cannot invalidate an index.
    if (first) {
        data()[*first].append_ = true;
    } else {
        record_known_header_index(prepared.known_bit_, index);
    }
}

http_response_header& http_response_headers::collapse_response_headers(http_response_header& retained, std::uint32_t known_bit) noexcept {
    const auto key = retained.name();
    // Upsert always retains the first matching line.
    erase_headers_if(&retained + 1, [key, known_bit](const http_response_header& header) noexcept {
        return detail::response_header_matches(header, key, known_bit);
    });
    return retained;
}

bool http_response_headers::remove_header_validated(std::string_view key, std::uint32_t known_bit) noexcept {
    if (known_bit != 0) {
        return remove_known_headers(known_bit);
    }
    http_response_header retired_key_header;
    const bool removed = erase_headers_if(mutable_begin(), [&key, &retired_key_header](http_response_header& header) noexcept {
        if (!http_ascii_equals_ignore_case(header.name(), key)) {
            return false;
        }
        if (retired_key_header.bytes_ == nullptr) {
            // Keep the first matching name alive even if key borrowed a line
            // that will be removed or moved during compaction.
            retired_key_header = std::exchange(header, http_response_header{});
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
    return (known_header_bits_ & bits) != 0 && erase_headers_if(mutable_begin(), [bits](const http_response_header& header) noexcept {
        return (header.known_bit_ & bits) != 0;
    });
}

void http_response_headers::remove_headers_if(void* context, bool (*matches)(void*, std::string_view) noexcept) noexcept {
    erase_headers_if(mutable_begin(), [context, matches](const http_response_header& header) noexcept {
        return matches(context, header.name());
    });
}

void http_response_headers::add_vary_token(std::string_view token) {
    // Vary is a list field (RFC 9110 section 12.5.5): wildcard and membership
    // are decided across every line, not only the indexed first occurrence.
    token = http_trim_ows(token);
    if (token.empty()) {
        return;
    }
    const bool wildcard_token = token == "*";
    if (!wildcard_token && !is_valid_http_header_name(token)) {
        throw std::invalid_argument("invalid HTTP Vary header token");
    }

    std::size_t value_size = token.size();
    constexpr auto max_value_size = static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)()) - 4;
    detail::validate_response_header_storage_size(4, value_size);
    if ((known_header_bits_ & detail::response_header_vary) != 0) {
        for (const auto& header_value : *this) {
            if (detail::http_response_header_access::known_bit(header_value) != detail::response_header_vary) {
                continue;
            }
            const auto value = header_value.value();
            const auto present = http_find_header_token(value, [token](std::string_view member) noexcept {
                return member == "*" || http_ascii_equals_ignore_case(member, token);
            });
            if (!present.empty()) {
                return;
            }
            if (!wildcard_token && !http_trim_ows(value).empty()) {
                if (value.size() > max_value_size - value_size || max_value_size - value_size - value.size() < 2) {
                    throw std::length_error("HTTP response header is too large");
                }
                value_size += value.size() + 2;
            }
        }
    }

    if (wildcard_token) {
        header("Vary", "*");
        return;
    }
    if (value_size == token.size()) {
        header("Vary", token);
        return;
    }

    // Build independently: token may borrow a field that publication retires.
    auto prepared = make_uninitialized_header("Vary", value_size, detail::response_header_vary);
    auto* output = detail::http_response_header_access::value_begin(prepared);
    for (const auto& header_value : *this) {
        if (detail::http_response_header_access::known_bit(header_value) != detail::response_header_vary) {
            continue;
        }
        const auto value = header_value.value();
        if (!http_trim_ows(value).empty()) {
            std::memcpy(output, value.data(), value.size());
            output += value.size();
            *output++ = ',';
            *output++ = ' ';
        }
    }
    std::memcpy(output, token.data(), token.size());
    // Existing lines and token are validated; comma-joining preserves validity.
    publish_header(prepared);
}

}  // namespace ruvia
