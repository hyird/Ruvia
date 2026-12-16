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
#include "http_response_headers_ops.h"
#include "http_wire_writer.h"
#include "response_header_batch.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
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
        // A wildcard supersedes the other names, not their validation.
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

    // Mark matches in place so missing names keep their first spelling and
    // order. A single unchanged line needs neither a copy nor a rewrite.
    std::size_t remaining = missing.size();
    std::optional<std::string_view> first;
    bool repeated = false;
    detail::http_field_list_text combined;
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
        if (!repeated && !first->empty()) {
            combined.append_member(*first);
        }
        repeated = true;
        if (!listed.empty()) {
            combined.append_member(listed);
        }
    }
    if (!repeated) {
        if (wildcard || remaining == 0) {
            return;
        }
        if (first && !first->empty()) {
            combined.append_member(*first);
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

}  // namespace ruvia
