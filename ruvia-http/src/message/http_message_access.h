#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_headers.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

struct http_request_access final {
    static_assert(http_request_header_block::known_slots == http_field_kind_count - 1);

    [[nodiscard]] static http_request make() noexcept {
        return http_request();
    }

    static void reset(http_request& request) noexcept {
        request = http_request();
    }

    // All callers supply a known kind, never http_field_kind::other.
    [[nodiscard]] static std::string_view known_header(const http_request& request, http_field_kind name) noexcept {
        const auto fields = request.headers();
        const auto first = request.headers_.first_index(http_field_kind_known_slot(name));
        return first == fields.size() ? std::string_view{} : fields[first].value();
    }

    [[nodiscard]] static bool has_known_header(const http_request& request, http_field_kind name) noexcept {
        return (request.headers_.present_ & http_field_kind_known_bit(name)) != 0;
    }

    [[nodiscard]] static bool has_repeated_known_header(const http_request& request, http_field_kind name) noexcept {
        return request.headers_.has_repeated_known_slot(http_field_kind_known_slot(name));
    }

    [[nodiscard]] static http_unique_field_lookup unique_known_header(const http_request& request, http_field_kind name) noexcept {
        const auto slot = http_field_kind_known_slot(name);
        const auto index = request.headers_.first_index(slot);
        if (index == request.headers_.size_) {
            return {};
        }
        if (request.headers_.has_repeated_known_slot(slot)) {
            return {.status_ = unique_lookup_status::repeated};
        }
        return {.status_ = unique_lookup_status::found, .value_ = request.headers()[index].value()};
    }

    template <typename visitor_type>
    static bool visit_known_headers(const http_request& request, http_field_kind name, visitor_type&& visitor) {
        const auto slot = http_field_kind_known_slot(name);
        const auto headers = request.headers();
        const auto first = request.headers_.first_index(slot);
        if (first == headers.size()) {
            return true;
        }
        if (!visitor(headers[first].value())) {
            return false;
        }
        if (request.headers_.has_repeated_known_slot(slot)) {
            for (std::size_t i = first + 1; i < headers.size(); ++i) {
                if (request.headers_.kind_at(i) == name && !visitor(headers[i].value())) {
                    return false;
                }
            }
        }
        return true;
    }

    static void set_method(http_request& request, std::string_view method) noexcept {
        request.method_ = method;
        request.known_method_ = classify_http_method(method);
    }

    static void set_method(http_request& request, std::string_view method, http_known_method known_method) noexcept {
        request.method_ = method;
        request.known_method_ = known_method;
    }

    static void set_target(http_request& request, std::string_view target) noexcept {
        request.target_ = target;
    }

    static void set_scheme(http_request& request, std::string_view scheme) noexcept {
        request.scheme_ = scheme;
    }

    static void set_authority(http_request& request, std::string_view authority) noexcept {
        request.authority_ = authority;
    }

    static void set_protocol(http_request& request, std::string_view protocol) noexcept {
        request.protocol_ = protocol;
    }

    static void set_target_form(http_request& request, ::ruvia::http_request_target_form form) noexcept {
        request.target_form_ = form;
    }

    static void set_path(http_request& request, std::string_view path) noexcept {
        request.path_ = path;
    }

    static void set_query_string(http_request& request, std::string_view query_string) noexcept {
        request.query_string_ = query_string;
    }

    static void set_protocol_version(http_request& request, http_protocol_version protocol_version) noexcept {
        request.protocol_version_ = protocol_version;
    }

    static void apply_target_view(http_request& request, const http_request_target_view& target_view) noexcept {
        request.path_ = target_view.path_;
        request.query_string_ = target_view.query_;
        request.scheme_ = target_view.scheme_;
        request.authority_ = target_view.authority_;
        request.target_form_ = target_view.form_;
    }

    // Only the allocation needs to outlive replacement of the request.
    [[nodiscard]] static http_request_header_block::heap_fields::allocation retire_headers(http_request& request) noexcept {
        if (auto* heap = std::get_if<http_request_header_block::heap_fields>(&request.headers_.storage_)) {
            return std::move(heap->views_);
        }
        return {};
    }

    // The input budget bounds the whole section before the first write. Bind
    // both arrays once; no growth or relocation is possible while filling them.
    class header_writer final {
    public:
        header_writer(http_request& request, std::size_t count) :
            block_(request.headers_),
            count_(count) {
            assert(block_.size_ == 0 && count <= max_http_header_fields);
            using block = http_request_header_block;
            auto* heap = std::get_if<block::heap_fields>(&block_.storage_);
            if (heap == nullptr || !heap->views_ || count > heap->views_.get_deleter().capacity_) {
                if (count <= block::inline_capacity) {
                    auto& local = heap == nullptr ? std::get<block::inline_fields>(block_.storage_) : block_.storage_.emplace<block::inline_fields>();
                    views_ = local.views_.data();
                    kinds_ = local.kinds_.data();
                    return;
                }
                // Allocate the array before the nonthrowing switch. Only
                // append starts element lifetimes, including on reuse.
                block::heap_fields::allocation views(std::allocator<http_header_view>{}.allocate(count), block::heap_fields::release{count});
                if (heap == nullptr) {
                    heap = &block_.storage_.emplace<block::heap_fields>(std::move(views));
                } else {
                    heap->views_.swap(views);
                }
            }
            views_ = heap->views_.get();
            kinds_ = heap->kinds_.data();
        }

        [[nodiscard]] bool full() const noexcept {
            return block_.size_ == count_;
        }

        void append(const http_header_view& field, http_field_kind kind) noexcept {
            assert(!full());
            const auto index = block_.size_;
            std::construct_at(views_ + index, field);
            kinds_[index] = kind;
            if (kind != http_field_kind::other) {
                const auto bit = http_field_kind_known_bit(kind);
                if ((block_.present_ & bit) == 0) {
                    block_.first_[http_field_kind_known_slot(kind)] = static_cast<std::uint8_t>(index);
                    block_.present_ |= bit;
                } else {
                    block_.repeated_ |= bit;
                }
            }
            ++block_.size_;
        }

        // RFC 9112 §§3.2.2–3.3: the target overrides the one received Host.
        void bind_host(std::string_view authority) noexcept {
            const auto index = block_.first_index(http_field_kind_known_slot(http_field_kind::host));
            if (index != block_.size_) {
                views_[index] = http_header_view{views_[index].name(), authority};
            }
        }

    private:
        http_request_header_block& block_;
        std::size_t count_;
        http_header_view* views_;
        http_field_kind* kinds_;
    };

    static void clear_for_reuse(http_request& request) noexcept {
        request.method_ = {};
        request.known_method_ = http_known_method::unknown;
        request.target_ = {};
        request.scheme_ = {};
        request.authority_ = {};
        request.protocol_ = {};
        request.path_ = {};
        request.query_string_ = {};
        request.protocol_version_ = http_protocol_version::http11;
        request.target_form_ = http_request_target_form::origin;
        request.body_ = {};
        auto& block = request.headers_;
        block.size_ = 0;
        block.present_ = 0;
        block.repeated_ = 0;
        constexpr std::size_t max_retained = 32;
        const auto* heap = std::get_if<http_request_header_block::heap_fields>(&block.storage_);
        if (heap != nullptr && heap->views_.get_deleter().capacity_ > max_retained) {
            auto retired = retire_headers(request);
            block.storage_.emplace<http_request_header_block::inline_fields>();
        }
    }

    [[nodiscard]] static http_field_kind header_kind(const http_request& request, std::size_t index) noexcept {
        return request.headers_.kind_at(index);
    }

    static void set_body(http_request& request, std::span<const std::byte> body) noexcept {
        request.body_ = body;
    }
};

[[nodiscard]] constexpr http_response_content_semantics classify_http_response_content_semantics(http_known_method request_method, http_status_code status_code) noexcept {
    if (status_code == http_status::switching_protocols) {
        return http_response_content_semantics::protocol_switch;
    }
    if (status_code.is_informational()) {
        return http_response_content_semantics::informational;
    }
    if (request_method == http_known_method::connect && status_code.is_successful()) {
        return http_response_content_semantics::connect_tunnel;
    }
    if (request_method == http_known_method::head || status_code == http_status::no_content || status_code == http_status::not_modified) {
        return http_response_content_semantics::without_content;
    }
    return http_response_content_semantics::with_content;
}

struct http_response_body_access final {
    [[nodiscard]] static const http_response_body& body(const http_response& response) noexcept {
        return response.body_;
    }
    [[nodiscard]] static const http_response_body& body(const http_response&& response) = delete;
};

struct http_response_header_state_access final {
    [[nodiscard]] static bool validated(const http_response_headers& headers, http_status_code status) noexcept {
        return headers.validated_status_ == status.value();
    }

    [[nodiscard]] static std::uint32_t known_bits(const http_response_headers& headers) noexcept {
        return headers.known_header_bits_;
    }

    [[nodiscard]] static const http_response_header* known_header(const http_response_headers& headers, std::uint32_t bit) noexcept {
        const auto index = headers.find_header_index({}, bit);
        return index ? headers.data() + *index : nullptr;
    }

    [[nodiscard]] static std::string_view known_header_value(const http_response_headers& headers, std::uint32_t bit) noexcept {
        const auto* const header_value = known_header(headers, bit);
        return header_value == nullptr ? std::string_view{} : header_value->value();
    }
};

struct http_response_header_access final {
    // Shared static name/value storage for owning preflight results and responses.
    static constexpr char preflight_vary_bytes[] = "VaryOrigin, Access-Control-Request-Method, Access-Control-Request-Headers";

    [[nodiscard]] static constexpr http_response_header make(const char* bytes_value, std::uint32_t name_size, std::uint32_t value_size, std::uint32_t known_bit, bool owned) noexcept {
        http_response_header header_value{};
        header_value.bytes_ = bytes_value;
        header_value.name_size_ = name_size;
        header_value.value_size_ = value_size;
        header_value.known_bit_ = known_bit;
        header_value.owned_ = owned;
        header_value.append_ = false;
        return header_value;
    }

    [[nodiscard]] static char* value_begin(http_response_header& header_value) noexcept {
        if (header_value.bytes_ == nullptr) {
            return nullptr;
        }
        return const_cast<char*>(header_value.bytes_) + header_value.name_size_;
    }

    [[nodiscard]] static char* value_end(http_response_header& header_value) noexcept {
        auto* const begin = value_begin(header_value);
        return begin == nullptr ? nullptr : begin + header_value.value_size_;
    }

    [[nodiscard]] static std::uint32_t known_bit(const http_response_header& header_value) noexcept {
        return header_value.known_bit_;
    }

    [[nodiscard]] static http_field_list_role field_role(const http_response_header& header_value) noexcept {
        return header_value.received_ ? http_field_list_role::recipient : http_field_list_role::sender;
    }
};

[[nodiscard]] inline std::uint32_t response_known_header_bits(const http_response& response) noexcept {
    return http_response_header_state_access::known_bits(response.headers());
}

[[nodiscard]] inline bool response_has_known_header(const http_response_headers& headers, std::uint32_t bit) noexcept {
    return (http_response_header_state_access::known_bits(headers) & bit) != 0;
}

[[nodiscard]] inline bool response_has_known_header(const http_response& response, std::uint32_t bit) noexcept {
    return response_has_known_header(response.headers(), bit);
}

// http_response_header stores both lengths in uint32_t and releases the one
// name/value allocation using their sum. Never let a public or runtime helper
// construct a descriptor whose wire/storage lengths cannot be represented;
// truncating either field would make the response header view disagree with
// the allocation and could turn a large application value into malformed wire
// bytes or an out-of-bounds read during emission.
[[nodiscard]] inline constexpr bool response_header_storage_size_fits(std::size_t name_size, std::size_t value_size) noexcept {
    constexpr auto max_size = static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)());
    return name_size <= max_size && value_size <= max_size && value_size <= max_size - name_size;
}

inline void validate_response_header_storage_size(std::size_t name_size, std::size_t value_size) {
    if (!response_header_storage_size_fits(name_size, value_size)) {
        throw std::length_error("HTTP response header is too large");
    }
}

// The one field-identity rule: known fields match by bit, unknown fields by
// case-insensitive name among unknown fields only.
[[nodiscard]] inline bool response_header_matches(const http_response_header& header_value, std::string_view key, std::uint32_t known_bit) noexcept {
    const auto header_known_bit = http_response_header_access::known_bit(header_value);
    return known_bit != 0 ? header_known_bit == known_bit : header_known_bit == 0 && http_ascii_equals_ignore_case(header_value.name(), key);
}

[[nodiscard]] inline bool response_header_storage_overlaps(const http_response_header& header_value, std::string_view value) noexcept {
    const auto name = header_value.name();
    if (name.data() == nullptr) {
        return false;
    }
    return http_text_overlaps({name.data(), name.size() + header_value.value().size()}, value);
}

struct http_header_access final {
    [[nodiscard]] static http_header make_empty() noexcept {
        return http_header{};
    }

    [[nodiscard]] static http_header make_static(const char* static_bytes, std::size_t name_size, std::size_t value_size) noexcept {
        return http_header(static_bytes, name_size, value_size);
    }

    template <typename fill_type>
    [[nodiscard]] static http_header make_filled(std::string_view name, std::size_t value_size, fill_type&& fill) {
        return http_header(name, value_size, http_header::name_case::preserve, std::forward<fill_type>(fill));
    }
};

struct http_header_block_access final {
    // The caller has bounded the additions, either by a section budget or
    // against the block's storage limit. Grow both stores before publishing.
    static void reserve_append(http_header_block& block, std::size_t count, std::size_t bytes) {
        const auto entries = block.size() + count;
        const auto total = block.storage_bytes() + bytes;
        if (entries > block.entries_.capacity() || total > block.storage_.capacity()) {
            block.reserve(geometric_capacity(block.entries_, entries), geometric_capacity(block.storage_, total));
        }
    }

    // Both stores are reserved and the slices do not borrow the destination.
    static void append_reserved(http_header_block& block, std::string_view name, std::string_view value) {
        block.storage_.append(name).append(value);
        block.entries_.push_back({block.storage_.size() - value.size(), block.storage_.size()});
    }

    static void append_lowercase_reserved(http_header_block& block, std::string_view name, std::string_view value) {
        const auto start = block.storage_bytes();
        append_reserved(block, name, value);
        http_ascii_lowercase_in_place(block.storage_.data() + start, name.size());
    }

    // The whole block is already normalized. Capture the old count because
    // source and destination may be the same block.
    static void append_block(http_header_block& block, const http_header_block& source) {
        const auto base = block.storage_bytes();
        const auto count = source.size();
        reserve_append(block, count, source.storage_bytes());
        block.storage_.append(source.storage_);
        for (std::size_t i = 0; i < count; ++i) {
            const auto ends = source.entries_[i];
            block.entries_.push_back({base + ends.name_end_, base + ends.value_end_, ends.forwarded_});
        }
    }
};

struct http_client_response_head_access final {
    [[nodiscard]] static http_client_response_head make(http_received_status status, http_protocol_version protocol_version) noexcept {
        return http_client_response_head(status, protocol_version);
    }

    [[nodiscard]] static http_header_block& headers(http_client_response_head& head) noexcept {
        return head.headers_;
    }
    static void content_length(http_client_response_head& head, std::optional<std::uint64_t> value) noexcept {
        head.content_length_ = value;
    }
};

}  // namespace ruvia::detail
