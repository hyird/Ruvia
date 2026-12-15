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

#include "http_connection_fields.h"
#include "http_content_range_wire.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_wire_writer.h"
#include "response_header_batch.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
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
            static constexpr auto headers = static_response_headers("Vary", response_header_vary, "Vary*", "VaryAccept-Encoding", "VaryOrigin", "VaryAccess-Control-Request-Headers", "VaryAccess-Control-Request-Method", http_response_header_access::preflight_vary_bytes);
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
    bulk_.reset();
    bulk_live_count_ = 0;
    size_ = 0;
}

void http_response_headers::move_from(http_response_headers&& other) noexcept {
    bulk_ = std::move(other.bulk_);
    bulk_live_count_ = std::exchange(other.bulk_live_count_, std::size_t{0});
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
    const bool block_owned = std::exchange(header_value.block_owned_, false);
    header_value.name_size_ = 0;
    header_value.value_size_ = 0;
    header_value.known_bit_ = 0;
    header_value.append_ = false;
    if (block_owned) {
        if (bulk_live_count_ != 0 && --bulk_live_count_ == 0) {
            bulk_.reset();
        }
        return;
    }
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
    std::unique_ptr<const char[]> pending(header_value.owned_ && !header_value.block_owned_ ? header_value.bytes_ : nullptr);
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

    [[nodiscard]] static std::optional<set_cookie_storage_key> parse(std::string_view value) noexcept {
        const auto parsed = parse_set_cookie(value);
        if (!parsed || !is_valid_http_header_name(parsed->name())) {
            return std::nullopt;
        }
        return set_cookie_storage_key{
            .name_ = parsed->name(),
            .path_ = parsed->path(),
            .domain_ = parsed->domain(),
            .partitioned_ = parsed->has(http_set_cookie_attribute::partitioned),
        };
    }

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
    const auto key = set_cookie_storage_key::parse(value);
    return key ? find_set_cookie_header(*key) : nullptr;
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

[[nodiscard]] const detail::http_field_classification& classify_response_header(std::string_view key, std::string_view value) {
    // Check the descriptor's representable storage before any grammar scan;
    // callers may provide a view over a bounded buffer with a hostile length.
    detail::validate_response_header_storage_size(key.size(), value.size());
    return detail::classify_http_field_name(key);
}

void validate_response_header_syntax(const detail::http_field_classification& field, std::string_view key, std::string_view value) {
    if (!field.valid_name(key)) {
        throw std::invalid_argument("invalid HTTP header name");
    }
    if (!is_valid_http_header_value(value)) {
        throw std::invalid_argument("invalid HTTP header value");
    }
}

void validate_response_header_value(detail::http_field_kind kind, std::string_view value) {
    if (kind == detail::http_field_kind::other) {
        return;
    }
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

}  // namespace

// A transfer borrows the independent source until commit. A replacement
// edits one slot; consecutive additions share a single source range.
class http_response_headers::descriptor_stage final {
    using source_range = std::span<const http_response_header>;
    using known_field = detail::http_response_header_batch_access::known_field;

    struct overwrite final {
        const char* name_;
        const char* value_;
    };

    struct staged_edit final {
        std::size_t index_;
        std::variant<overwrite, source_range, http_response_header, const known_field*> field_;
    };

    // Validated names are nonempty and contiguous with their values.
    [[nodiscard]] static std::size_t text_size(const http_response_header& field) noexcept {
        return static_cast<std::size_t>(field.name_size_) + field.value_size_;
    }

    static void copy_text(http_response_header& field, char*& cursor) noexcept {
        const auto size = text_size(field);
        std::memcpy(cursor, field.bytes_, size);
        field.bytes_ = cursor;
        cursor += size;
    }

public:
    // Clones and transfers share the same layout. A single owned line can
    // free its own allocation, leaving the block slot for a later batch.
    class text_plan final {
    public:
        void add(std::size_t size) {
            if (size > (std::numeric_limits<std::size_t>::max)() - bytes_) {
                throw std::length_error("HTTP response header table is too large");
            }
            bytes_ += size;
            ++count_;
        }

        void add(source_range fields) {
            for (const auto& field : fields) {
                if (field.owned_) {
                    add(text_size(field));
                }
            }
        }

        void copy(http_response_header& field, const http_header_view& input, char*& cursor) const noexcept {
            std::memcpy(cursor, input.name().data(), input.name().size());
            if (!input.value().empty()) {
                std::memcpy(cursor + input.name().size(), input.value().data(), input.value().size());
            }
            field.bytes_ = cursor;
            field.value_size_ = static_cast<std::uint32_t>(input.value().size());
            field.owned_ = true;
            field.block_owned_ = count_ > 1;
            cursor += text_size(field);
        }

        [[nodiscard]] std::unique_ptr<char[]> allocate() const {
            return bytes_ == 0 ? nullptr : std::make_unique_for_overwrite<char[]>(bytes_);
        }

        void copy(http_response_header& field, char*& cursor) const noexcept {
            if (field.owned_) {
                copy_text(field, cursor);
                field.block_owned_ = count_ > 1;
            }
        }

        void commit(http_response_headers& owner, std::unique_ptr<char[]> block) const noexcept {
            if (count_ > 1) {
                owner.bulk_ = std::move(block);
                owner.bulk_live_count_ = count_;
            } else {
                (void)block.release();
            }
        }

    private:
        std::size_t bytes_{0};
        std::size_t count_{0};
    };

    // Inherited slots precede the input slots. Only the latter are indexed;
    // moving a winner into an inherited position never changes that index.
    struct batch_slot final {
        const http_header_view* input_;
        const char* shared_text_;
        std::uint32_t bit_;
        bool append_;
        bool removed_;
        bool canonical_cookie_;

        [[nodiscard]] http_header_view text(source_range original, std::size_t index) const noexcept {
            if (!input_) {
                return {original[index].name(), original[index].value()};
            }
            return canonical_cookie_ ? http_header_view{"Set-Cookie", input_->value()} : *input_;
        }
    };

    // Indices refer to the first occurrence. A replacement may change the
    // spelling of the key, but not its ASCII-folded identity.
    class extension_index final {
    public:
        explicit extension_index(std::size_t limit) :
            capacity_(std::bit_ceil(limit * 2)) {
            static_assert(max_http_header_fields <= (std::numeric_limits<std::uint16_t>::max)());
            if (capacity_ <= local_.size()) {
                std::fill_n(local_.begin(), capacity_, std::uint16_t{0});
            } else {
                overflow_ = std::make_unique<std::size_t[]>(capacity_);
            }
        }

        template <typename name_at_type>
        [[nodiscard]] std::optional<std::size_t> find_or_record(std::string_view name, name_at_type name_at, std::optional<std::size_t> insert_at = std::nullopt) noexcept {
            const auto hash = detail::http_ascii_case_insensitive_hash(name);
            const auto probe = [&]<typename index_type>(index_type* names) -> std::optional<std::size_t> {
                auto slot = static_cast<std::size_t>(hash) & (capacity_ - 1);
                while (names[slot] != 0) {
                    const auto index = static_cast<std::size_t>(names[slot]) - 1;
                    if (http_ascii_equals_ignore_case(name_at(index), name)) {
                        return index;
                    }
                    slot = (slot + 1) & (capacity_ - 1);
                }
                if (insert_at) {
                    names[slot] = static_cast<index_type>(*insert_at + 1);
                }
                return std::nullopt;
            };
            return overflow_ ? probe(overflow_.get()) : probe(local_.data());
        }

    private:
        std::size_t capacity_;
        std::array<std::uint16_t, 2 * max_http_header_fields> local_;
        std::unique_ptr<std::size_t[]> overflow_;
    };

    class batch_index final {
    public:
        explicit batch_index(std::size_t limit) {
            if (limit > inline_capacity) {
                extensions_.emplace(limit);
            }
        }

        [[nodiscard]] std::optional<std::size_t> find_or_record(std::span<const batch_slot> slots, std::string_view name, std::uint32_t bit, std::optional<std::size_t> insert_at = std::nullopt) noexcept {
            if (bit != 0) {
                auto& index = known_[std::countr_zero(bit)];
                if ((seen_ & bit) != 0) {
                    return index;
                }
                if (insert_at) {
                    seen_ |= bit;
                    index = *insert_at;
                }
                return std::nullopt;
            }
            const auto name_at = [slots](std::size_t i) noexcept {
                return slots[i].input_->name();
            };
            if (extensions_) {
                return extensions_->find_or_record(name, name_at, insert_at);
            }
            for (std::size_t i = 0; i < slots.size(); ++i) {
                if (slots[i].bit_ == 0 && http_ascii_equals_ignore_case(name_at(i), name)) {
                    return i;
                }
            }
            return std::nullopt;
        }

    private:
        std::uint32_t seen_{0};
        std::array<std::size_t, std::bit_width(detail::response_header_proxy_connection)> known_;
        std::optional<extension_index> extensions_;
    };

    enum class batch_mode : std::uint8_t { apply,
        forward,
        freshen };

    static void build_fields(http_response_headers& result, source_range original, std::span<const http_header_view> fields, batch_mode mode, std::size_t additional_fields = 0) {
        const auto available = result.heap_.max_size() - original.size();
        if (fields.size() > available || additional_fields > available - fields.size()) {
            throw std::length_error("HTTP response header table is too large");
        }
        const auto limit = original.size() + fields.size();
        std::array<batch_slot, 64> local_plan;
        const auto storage = limit > local_plan.size() ? std::make_unique_for_overwrite<batch_slot[]>(limit) : nullptr;
        const std::span plan(storage ? storage.get() : local_plan.data(), limit);
        const auto inputs = plan.subspan(original.size());
        batch_index names(fields.size());
        std::size_t used = 0;
        for (const auto& field : fields) {
            const auto& classification = classify_response_header(field.name(), field.value());
            const auto bit = classification.response_bit_;
            const auto builtin = make_static_header(field.name(), field.value(), bit);
            if (!builtin) {
                // The cache parser already rejected malformed field lines.
                if (mode != batch_mode::freshen) {
                    validate_response_header_syntax(classification, field.name(), field.value());
                }
                validate_response_header_value(classification.kind_, field.value());
            }
            batch_slot incoming{&field, builtin ? builtin->bytes_ : nullptr, bit, false, false, false};
            const auto first = names.find_or_record(inputs.first(used), field.name(), bit, used);
            if (!first) {
                inputs[used++] = incoming;
                continue;
            }
            auto& retained = inputs[*first];
            require_appendable(bit);
            retained.append_ = true;
            incoming.append_ = true;
            if (bit == detail::response_header_set_cookie) {
                incoming.canonical_cookie_ = true;
                if (const auto key = set_cookie_storage_key::parse(field.value())) {
                    const auto candidates = inputs.subspan(*first, used - *first);
                    const auto match = std::ranges::find_if(candidates, [&](const batch_slot& slot) noexcept {
                        return slot.bit_ == bit && key->matches(slot.input_->value());
                    });
                    if (match != candidates.end()) {
                        *match = incoming;
                        continue;
                    }
                }
            }
            inputs[used++] = incoming;
        }

        // Normal overlays reuse the first inherited slot. A 304 instead
        // emits all replacements after surviving fields, in validation order.
        const auto discard_bits = mode == batch_mode::forward ? detail::response_header_content_length | detail::response_header_transfer_encoding : 0U;
        auto count = original.size() + used;
        for (std::size_t i = 0; i < original.size(); ++i) {
            const auto& field = original[i];
            auto& slot = plan[i];
            const bool discard = (field.known_bit_ & discard_bits) != 0 || (mode == batch_mode::freshen && http_ascii_equals_ignore_case(field.name(), "Age"));
            slot = {nullptr, field.owned_ ? nullptr : field.bytes_, field.known_bit_, field.append_, discard, false};
            if (discard) {
                --count;
                continue;
            }
            if (const auto first = names.find_or_record(inputs.first(used), field.name(), field.known_bit_)) {
                auto& replacement = inputs[*first];
                if (mode == batch_mode::freshen || replacement.removed_) {
                    slot.removed_ = true;
                } else {
                    slot = replacement;
                    replacement.removed_ = true;
                }
                --count;
            }
        }
        if (count > inline_capacity) {
            result.reserve(count + additional_fields);
        }
        pack_fields(result, original, plan.first(original.size() + used));
    }

    static void pack_fields(http_response_headers& result, source_range original, std::span<const batch_slot> plan) {
        text_plan packed;
        for (std::size_t i = 0; i < plan.size(); ++i) {
            const auto& slot = plan[i];
            if (slot.removed_) {
                continue;
            }
            const auto line = slot.text(original, i);
            if (!slot.shared_text_) {
                packed.add(line.name().size() + line.value().size());
            }
            auto field = detail::http_response_header_access::make(slot.shared_text_, static_cast<std::uint32_t>(line.name().size()), static_cast<std::uint32_t>(line.value().size()), slot.bit_, false);
            field.append_ = slot.append_;
            result.record_known_header_index(slot.bit_, result.size());
            result.append_prepared_header(field);
        }
        // Null descriptors own nothing if allocation fails. Only surviving
        // dynamic text is copied, into one independently owned allocation.
        auto block = packed.allocate();
        if (block) {
            auto* cursor = block.get();
            auto* destination = result.data();
            for (std::size_t i = 0; i < plan.size(); ++i) {
                if (plan[i].removed_) {
                    continue;
                }
                if (!destination->bytes_) {
                    packed.copy(*destination, plan[i].text(original, i), cursor);
                }
                ++destination;
            }
            packed.commit(result, std::move(block));
        }
    }

    static void require_appendable(std::uint32_t bit) {
        if (detail::response_header_append_forbidden(bit)) {
            throw std::invalid_argument("HTTP response header cannot be appended");
        }
    }

    static void write_field(http_response_headers& owner, std::string_view key, std::string_view value, std::uint32_t known_bit, bool append) {
        if (append) {
            require_appendable(known_bit);
            if (known_bit == detail::response_header_set_cookie) {
                key = "Set-Cookie";
                if (auto* retained = owner.find_set_cookie_header(value)) {
                    owner.assign(*retained, key, value, known_bit);
                    retained->append_ = true;
                    return;
                }
            }
            owner.append_occurrence(owner.make_header(key, value, known_bit));
            return;
        }
        (void)owner.upsert_header(key, known_bit, [&](http_response_header* existing) -> http_response_header& {
            if (existing != nullptr) {
                owner.assign(*existing, key, value, known_bit);
                return *existing;
            }
            return owner.append_header(owner.make_header(key, value, known_bit));
        });
    }

    explicit descriptor_stage(http_response_headers& owner) noexcept :
        owner_(owner),
        original_(owner.data(), owner.size()) {}
    descriptor_stage(const descriptor_stage&) = delete;
    descriptor_stage& operator=(const descriptor_stage&) = delete;

    ~descriptor_stage() noexcept {
        for (const auto& edit : edits_.view()) {
            if (const auto* field = std::get_if<http_response_header>(&edit.field_); field && field->owned_) {
                const std::unique_ptr<const char[]> retired(field->bytes_);
            }
        }
    }

    void mark_remove_known_headers(std::uint32_t bits) {
        if ((owner_.known_header_bits_ & bits) == 0) {
            return;
        }
        const auto marks = ensure_slots();
        for (std::size_t i = 0; i < original_.size(); ++i) {
            if ((original_[i].known_bit_ & bits) != 0 && !marks[i].remove_) {
                marks[i].remove_ = true;
                ++removed_;
            }
        }
    }

    // Distinct known fields and their text stay alive through commit.
    void stage_known(const known_field& input) {
        const auto name = input.line_.name();
        const auto value = input.line_.value();
        const auto first = owner_.find_header_index(name, input.bit_);
        if (const auto builtin = owner_.make_static_header(name, value, input.bit_)) {
            stage_prepared_known(*builtin, first);
        } else if (first && original_[*first].owned_ && original_[*first].name_size_ == name.size() && original_[*first].value_size_ == value.size() && !detail::response_header_storage_overlaps(original_[*first], value)) {
            collapse_replaced_slot(*first, input.bit_);
            edits_.append({*first, overwrite{name.data(), value.data()}});
        } else if (owner_.bulk_) {
            stage_prepared_known(owner_.make_owned_header(name, value, input.bit_), first);
        } else {
            packed_.add(name.size() + value.size());
            if (first) {
                collapse_replaced_slot(*first, input.bit_);
            } else {
                ++additions_;
            }
            edits_.append({first.value_or(original_.size()), &input});
        }
    }
    void stage_known(const known_field&&) = delete;

    void stage_weak_etag(std::string_view strong_etag) {
        const auto first = owner_.find_header_index("ETag", detail::response_header_etag);
        auto prepared = owner_.make_uninitialized_header("ETag", strong_etag.size() + 2U, detail::response_header_etag);
        auto* const out = detail::http_response_header_access::value_begin(prepared);
        out[0] = 'W';
        out[1] = '/';
        std::memcpy(out + 2, strong_etag.data(), strong_etag.size());
        stage_prepared_known(prepared, first);
    }

    // The caller owns this disposable source by value. Only one packed
    // allocation can belong to a block, so two live packs require copying.
    void apply_owned(http_response_headers& source) {
        if (!owner_.bulk_ || !source.bulk_) {
            donor_ = &source;
        }
        stage_transfer(source, http_response_header_transfer::apply);
        commit();
        if (donor_) {
            if (source.bulk_) {
                owner_.bulk_ = std::move(source.bulk_);
                owner_.bulk_live_count_ = std::exchange(source.bulk_live_count_, 0);
            }
            // All surviving descriptors now belong to the destination.
            source.truncate(source.mutable_begin());
            source.known_header_bits_ = 0;
        }
    }

    void stage_transfer(const http_response_headers& source, http_response_header_transfer mode) {
        // Each known bit accounts for at least one line. The remaining
        // lines are extensions or repetitions of known fields.
        const auto extension_bound = [](const http_response_headers& headers) noexcept {
            return headers.size() - static_cast<std::size_t>(std::popcount(headers.known_header_bits_));
        };
        const auto conflicts = owner_.known_header_bits_ | (mode == http_response_header_transfer::assign ? detail::response_header_content_type : 0U);
        const auto may_share_extensions = extension_bound(owner_) != 0 && extension_bound(source) != 0;
        if ((source.known_header_bits_ & conflicts) == 0 && !may_share_extensions) {
            stage_range(original_.size(), {source.begin(), source.size()});
            return;
        }
        if (mode == http_response_header_transfer::assign && (source.known_header_bits_ & detail::response_header_set_cookie) != 0) {
            mark_remove_known_headers(detail::response_header_set_cookie);
        }
        // Only original occurrences can match. Additions never enter the index.
        const auto name_at = [this](std::size_t i) noexcept {
            return original_[i].name();
        };
        std::optional<extension_index> extensions;
        if (may_share_extensions && original_.size() > inline_capacity && extension_bound(source) > inline_capacity) {
            extensions.emplace(original_.size());
            for (std::size_t i = 0; i < original_.size(); ++i) {
                if (original_[i].known_bit_ == 0) {
                    (void)extensions->find_or_record(name_at(i), name_at, i);
                }
            }
        }
        auto* first = source.begin();
        for (const auto& field : source) {
            const auto match = field.known_bit_ == 0 && extensions ? extensions->find_or_record(field.name(), name_at) : owner_.find_header_index(field.name(), field.known_bit_);
            const auto index = transfer_index(field, mode, match);
            if (index == original_.size()) {
                continue;
            }
            // A skipped or replaced line ends the preceding run of additions.
            stage_range(original_.size(), {first, &field});
            first = &field + 1;
            if (!index) {
                // Paired list lines stay in the destination. Retire the
                // skipped source line before transferring its pack's count.
                if (donor_) {
                    donor_->release_header(donor_->data()[&field - source.begin()]);
                }
                continue;
            }
            const auto& old = original_[*index];
            if (!donor_ && field.owned_ && old.owned_ && old.value_size_ == field.value_size_) {
                // Matching names have the same length, including case variants.
                edits_.append({*index, overwrite{field.bytes_, field.value().data()}});
            } else {
                stage_range(*index, {&field, 1});
            }
        }
        stage_range(original_.size(), {first, source.end()});
    }

    void commit() {
        if (edits_.size() == 0 && removed_ == 0) {
            return;
        }
        auto block = packed_.allocate();
        // The descriptor reservation is the last fallible step: after it
        // succeeds original_ may no longer point at the live table.
        owner_.reserve(original_.size() - removed_ + additions_);
        publish(std::move(block));
    }

private:
    struct slot_mark final {
        bool consumed_;
        bool plural_;
        bool remove_;
    };

    // nullopt skips a line; the original end denotes an addition.
    [[nodiscard]] std::optional<std::size_t> transfer_index(const http_response_header& field, http_response_header_transfer mode, std::optional<std::size_t> first) {
        const auto bit = field.known_bit_;
        if (mode == http_response_header_transfer::assign && bit == detail::response_header_content_type) {
            return std::nullopt;
        }
        if (!first) {
            return original_.size();
        }
        if (bit == detail::response_header_set_cookie) {
            if (mode != http_response_header_transfer::assign) {
                if (const auto* match = owner_.find_set_cookie_header(field.value())) {
                    return static_cast<std::size_t>(match - original_.data());
                }
                ensure_slots()[*first].plural_ = true;
            }
            return original_.size();
        }
        const auto name = field.name();
        if (!field.append_) {
            if (mode == http_response_header_transfer::merge) {
                return std::nullopt;
            }
            collapse_replaced_slot(*first, bit, name);
            return first;
        }

        const auto marks = ensure_slots();
        const auto limit = original_[*first].append_ ? original_.size() : *first + 1;
        for (auto i = *first; i < limit; ++i) {
            if (!marks[i].consumed_ && original_[i].value() == field.value() && detail::response_header_matches(original_[i], name, bit)) {
                marks[i].consumed_ = true;
                return std::nullopt;
            }
        }
        marks[*first].plural_ = true;
        return original_.size();
    }

    void stage_range(std::size_t index, source_range fields) {
        if (fields.empty()) {
            return;
        }
        if (index == original_.size()) {
            additions_ += fields.size();
        }
        if (donor_ || !owner_.bulk_) {
            if (!donor_) {
                packed_.add(fields);
            }
            edits_.append({index, fields});
            return;
        }
        // Never relocate a live block to make room for a later batch.
        if (edits_.size() <= inline_capacity) {
            edits_.reserve(edits_.size() + fields.size());
        }
        for (auto field : fields) {
            std::unique_ptr<char[]> copy;
            if (field.owned_) {
                copy = std::make_unique_for_overwrite<char[]>(text_size(field));
                auto* cursor = copy.get();
                copy_text(field, cursor);
                field.block_owned_ = false;
            }
            field.append_ |= field.known_bit_ == detail::response_header_set_cookie;
            edits_.append({index, field});
            (void)copy.release();
        }
    }

    [[nodiscard]] http_response_header transfer_field(http_response_header field, char*& cursor) const noexcept {
        if (!donor_) {
            packed_.copy(field, cursor);
        }
        field.append_ |= field.known_bit_ == detail::response_header_set_cookie;
        return field;
    }

    void append(http_response_header field) noexcept {
        const auto index = owner_.size();
        owner_.append_prepared_header(field);
        owner_.record_known_header_index(field.known_bit_, index);
    }

    void publish(std::unique_ptr<char[]> block) noexcept {
        auto* cursor = block.get();
        // A generated value may borrow a field about to be erased or replaced.
        // Resolve those slices before the first mutation, not at append time.
        if (block) {
            for (auto& edit : edits_.mutable_view()) {
                if (const auto* pending = std::get_if<const known_field*>(&edit.field_)) {
                    const auto& input = **pending;
                    auto field = detail::http_response_header_access::make(nullptr, static_cast<std::uint32_t>(input.line_.name().size()), 0, input.bit_, false);
                    packed_.copy(field, input.line_, cursor);
                    edit.field_ = field;
                }
            }
        }
        const auto append_index = original_.size();
        for (const auto& edit : edits_.view()) {
            if (edit.index_ == append_index) {
                continue;
            }
            auto& current = owner_.data()[edit.index_];
            if (const auto* text = std::get_if<overwrite>(&edit.field_)) {
                auto* const dst = const_cast<char*>(current.bytes_);
                std::memcpy(dst, text->name_, current.name_size_);
                if (current.value_size_ != 0) {
                    std::memcpy(dst + current.name_size_, text->value_, current.value_size_);
                }
                current.append_ = current.known_bit_ == detail::response_header_set_cookie;
            } else {
                owner_.release_header(current);
                const auto* range = std::get_if<source_range>(&edit.field_);
                current = range ? transfer_field(range->front(), cursor) : std::get<http_response_header>(edit.field_);
            }
        }
        if (slots_.size() != 0) {
            const auto marks = slots_.view();
            auto* const first = owner_.data();
            owner_.erase_headers_if(first, [first, marks](http_response_header& field) noexcept {
                const auto& mark = marks[static_cast<std::size_t>(&field - first)];
                field.append_ |= mark.plural_;
                return mark.remove_;
            });
        }
        if (additions_ != 0) {
            for (const auto& edit : edits_.view()) {
                if (edit.index_ != append_index) {
                    continue;
                }
                if (const auto* range = std::get_if<source_range>(&edit.field_)) {
                    for (const auto& field : *range) {
                        append(transfer_field(field, cursor));
                    }
                } else {
                    append(std::get<http_response_header>(edit.field_));
                }
            }
        }
        packed_.commit(owner_, std::move(block));
        edits_.clear();
    }

    [[nodiscard]] std::span<slot_mark> ensure_slots() {
        if (slots_.size() == 0 && !original_.empty()) {
            slots_.reserve(original_.size());
            for (std::size_t i = 0; i < original_.size(); ++i) {
                slots_.append({});
            }
        }
        return slots_.mutable_view();
    }

    void collapse_replaced_slot(std::size_t first, std::uint32_t known_bit, std::string_view key = {}) {
        if (slots_.size() != 0) {
            auto marks = slots_.mutable_view();
            if (marks[first].remove_) {
                marks[first].remove_ = false;
                --removed_;
            }
        }
        if (original_[first].append_) {
            auto marks = ensure_slots();
            for (auto i = first + 1; i < original_.size(); ++i) {
                if (!marks[i].remove_ && detail::response_header_matches(original_[i], key, known_bit)) {
                    marks[i].remove_ = true;
                    ++removed_;
                }
            }
        }
    }

    void stage_prepared_known(http_response_header prepared, std::optional<std::size_t> first) {
        std::unique_ptr<const char[]> guard(prepared.owned_ && !prepared.block_owned_ ? prepared.bytes_ : nullptr);
        if (first) {
            collapse_replaced_slot(*first, prepared.known_bit_);
        }
        edits_.append({first.value_or(original_.size()), prepared});
        if (!first) {
            ++additions_;
        }
        (void)guard.release();
    }

    http_response_headers& owner_;
    std::span<const http_response_header> original_;
    http_response_headers* donor_{nullptr};
    detail::http_header_descriptor_storage<slot_mark> slots_;
    detail::http_header_descriptor_storage<staged_edit, inline_capacity> edits_;
    text_plan packed_;
    std::size_t additions_{0};
    std::size_t removed_{0};
};

http_response_headers http_response_headers::clone(std::size_t additional_headers) const {
    const auto existing = size();
    if (additional_headers > heap_.max_size() - existing) {
        throw std::length_error("HTTP response header table is too large");
    }
    descriptor_stage::text_plan packed;
    packed.add({data(), existing});
    http_response_headers copy;
    copy.reserve(existing + additional_headers);
    auto block = packed.allocate();
    auto* cursor = block.get();
    for (auto field : *this) {
        packed.copy(field, cursor);
        (void)copy.append_prepared_header(field);
    }
    packed.commit(copy, std::move(block));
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

void http_response_headers::apply_content_encoding_headers(std::string_view content_encoding, std::optional<std::size_t> encoded_body_size) {
    detail::validate_response_header_storage_size(std::string_view("Content-Encoding").size(), content_encoding.size());
    // Coding-list parsing permits field-line OWS; publish normalized field
    // content so the same response can be emitted by HTTP/1 and HTTP/2.
    content_encoding = http_trim_ows(content_encoding);
    detail::response_field_state fields;
    if (detail::validate_response_field(detail::http_field_kind::content_encoding, content_encoding, fields) != detail::response_field_status::ok) {
        throw std::invalid_argument("invalid HTTP Content-Encoding header");
    }
    // RFC 9110 §8.8.3: the coded representation is not byte-identical to the
    // identity one, so a strong validator becomes weak. A value that is not an
    // entity-tag cannot be weakened unambiguously and is dropped (nginx gzip
    // filter, Pingora weaken_or_clear_etag).
    const auto current_etag = detail::http_response_header_state_access::known_header_value(*this, detail::response_header_etag);
    const bool etag_well_formed = is_valid_http_entity_tag(current_etag);
    // Byte ranges of the identity representation do not address the coded
    // one, and the framework never serves ranges of a body it encoded
    // (RFC 9110 §14.3).
    auto removed_bits = detail::response_header_accept_ranges;
    if (!encoded_body_size) {
        removed_bits |= detail::response_header_content_length;
    }
    if (!etag_well_formed) {
        removed_bits |= detail::response_header_etag;
    }

    using known_field = detail::http_response_header_batch_access::known_field;
    const known_field encoding{{"Content-Encoding", content_encoding}, detail::response_header_content_encoding};
    std::array<char, max_decimal_size> length_digits;
    const known_field length{{"Content-Length", encoded_body_size ? format_decimal(length_digits, *encoded_body_size) : std::string_view{}}, detail::response_header_content_length};
    descriptor_stage update(*this);
    update.mark_remove_known_headers(removed_bits);
    update.stage_known(encoding);
    if (etag_well_formed && !detail::http_is_weak_etag(current_etag)) {
        update.stage_weak_etag(current_etag);
    }
    if (encoded_body_size) {
        update.stage_known(length);
    }
    update.commit();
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
    descriptor_stage stage(*this);
    stage.stage_transfer(source, mode);
    stage.commit();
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
    if (const auto index = find_header_index(name, detail::classify_http_field_name(name).response_bit_)) {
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

void detail::http_response_header_batch_access::set_known(http_response& response, std::span<const known_field> fields) {
    auto& headers = response.headers_;
    if (fields.size() == 1) {
        const auto& [line, bit] = fields.front();
        detail::validate_response_header_storage_size(line.name().size(), line.value().size());
        http_response_headers::descriptor_stage::write_field(headers, line.name(), line.value(), bit, false);
        return;
    }
    http_response_headers::descriptor_stage stage(headers);
    for (const auto& field : fields) {
        detail::validate_response_header_storage_size(field.line_.name().size(), field.line_.value().size());
        stage.stage_known(field);
    }
    stage.commit();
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
    const auto& field = classify_response_header(key, value);
    validate_response_header_syntax(field, key, value);
    validate_response_header_value(field.kind_, value);
    descriptor_stage::write_field(*this, key, value, field.response_bit_, response_header_mode_appends(mode));
}

void detail::http_response_header_batch_access::apply_fields(http_response& response, std::span<const http_header_view> fields, std::size_t additional_fields) {
    using stage = http_response_headers::descriptor_stage;
    auto& headers = response.headers_;
    if (fields.size() == 1) {
        headers.header(fields.front().name(), fields.front().value());
        return;
    }
    if (headers.empty()) {
        stage::build_fields(headers, {}, fields, stage::batch_mode::apply, additional_fields);
        return;
    }
    http_response_headers staged;
    stage::build_fields(staged, {headers.begin(), headers.size()}, fields, stage::batch_mode::apply, additional_fields);
    headers.commit(std::move(staged));
}

void detail::http_response_header_batch_access::apply_owned(http_response& response, http_response_headers source) {
    auto& headers = response.headers_;
    if (headers.empty()) {
        headers.commit(std::move(source));
        return;
    }
    http_response_headers::descriptor_stage stage(headers);
    stage.apply_owned(source);
}

http_response_headers detail::http_response_header_batch_access::forwarded_fields(const http_response_headers& downstream, std::span<const http_header_view> fields) {
    using stage = http_response_headers::descriptor_stage;
    http_response_headers staged;
    stage::build_fields(staged, {downstream.begin(), downstream.size()}, fields, stage::batch_mode::forward);
    return staged;
}

void detail::http_response_header_batch_access::freshen(editable_http_headers target, std::span<const http_header_view> fields) {
    using stage = http_response_headers::descriptor_stage;
    if (auto* const block = std::get_if<http_response_headers*>(&target.target_)) {
        http_response_headers staged;
        stage::build_fields(staged, {(*block)->begin(), (*block)->size()}, fields, stage::batch_mode::freshen);
        (*block)->commit(std::move(staged));
        return;
    }

    // Raw header vectors preserve every occurrence, including Set-Cookie.
    // Own the replacements and their lookup keys before retiring any aliases.
    auto& stored = *std::get<std::vector<http_header>*>(target.target_);
    std::vector<http_header> incoming;
    incoming.reserve(fields.size());
    for (const auto& field : fields) {
        incoming.emplace_back(field.name(), field.value());
    }
    std::optional<stage::extension_index> names;
    const auto name_at = [&incoming](std::size_t i) noexcept {
        return incoming[i].name();
    };
    if (incoming.size() > http_response_headers::inline_capacity && !stored.empty()) {
        names.emplace(incoming.size());
        for (std::size_t i = 0; i < incoming.size(); ++i) {
            (void)names->find_or_record(name_at(i), name_at, i);
        }
    }
    const auto displaced = [&](const http_header& field) noexcept {
        const auto name = field.name();
        if (http_ascii_equals_ignore_case(name, "Age")) {
            return true;
        }
        if (names) {
            return names->find_or_record(name, name_at).has_value();
        }
        return std::ranges::any_of(incoming, [name](const http_header& replacement) noexcept {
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
    // From here on only nonthrowing moves and destruction remain.
    std::erase_if(stored, displaced);
    for (auto& field : incoming) {
        stored.push_back(std::move(field));
    }
}

void http_response_headers::remove_header(std::string_view key) {
    detail::validate_response_header_storage_size(key.size(), 0);
    if (!is_valid_http_header_name(key)) {
        throw std::invalid_argument("invalid HTTP header name");
    }
    (void)remove_header_validated(key, detail::classify_http_field_name(key).response_bit_);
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
