#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_framing_fields.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_stream.h"

namespace ruvia::detail {

// Shared outbound binary field-section builder for HTTP/2 (nghttp2_nv) and
// HTTP/3 (nghttp3_nv). Already-lowercase names and caller-owned values are
// borrowed. Owned lowercase names and formatted values stage explicit byte
// offsets into owned_ and materialize final nv_type pointers right before
// submission without null-pointer sentinels.
template <typename nv_type, std::uint8_t never_index_flag, std::uint8_t default_flag = 0>
class http_binary_field_section final {
public:
    http_binary_field_section() noexcept = default;
    http_binary_field_section(const http_binary_field_section&) = delete;
    http_binary_field_section& operator=(const http_binary_field_section&) = delete;
    http_binary_field_section(http_binary_field_section&&) = delete;
    http_binary_field_section& operator=(http_binary_field_section&&) = delete;

    // Both native libraries copy the section at submission. Start each build
    // with this guard so even an abandoned preparation retires all borrows.
    class release_guard final {
    public:
        explicit release_guard(http_binary_field_section& fields) noexcept :
            fields_(fields) {}
        release_guard(const release_guard&) = delete;
        release_guard& operator=(const release_guard&) = delete;

        ~release_guard() {
            fields_.release();
        }

    private:
        http_binary_field_section& fields_;
    };

    // Keep common sections warm; return oversized storage so one large field
    // section cannot pin descriptor buffers to an idle connection.
    void release() noexcept {
        http_clear_string_retaining_small(owned_);
        if (nv_.capacity() > http_retained_string_bytes / sizeof(nv_type)) {
            nv_ = std::vector<nv_type>();
        } else {
            nv_.clear();
        }
        if (patches_.capacity() > http_retained_string_bytes / sizeof(owned_patch)) {
            patches_ = std::vector<owned_patch>();
        } else {
            patches_.clear();
        }
    }

    void reserve(std::size_t fields) {
        nv_.reserve(fields);
    }

    // `name` must already be lowercase; both views must outlive the submission.
    void add(std::string_view name, std::string_view value) {
        add(name, value, http_field_never_indexed(name));
    }

    void add(std::string_view name, std::string_view value, bool sensitive) {
        nv_.push_back(nv_type{
            .name = native_bytes(name),
            .value = native_bytes(value),
            .namelen = name.size(),
            .valuelen = value.size(),
            .flags = sensitive ? never_index_flag : default_flag,
        });
    }

    // Copies `value`, which may be a temporary formatting buffer.
    void add_owned_value(std::string_view name, std::string_view value) {
        add_owned_value(name, value, http_field_never_indexed(name));
    }

    void add_owned_value(std::string_view name, std::string_view value, bool sensitive) {
        const std::size_t field_index = nv_.size();
        add(name, {}, sensitive);
        nv_.back().valuelen = value.size();
        if (!value.empty()) {
            const std::size_t offset = owned_.size();
            reserve_geometric(owned_, offset + value.size());
            reserve_geometric(patches_, patches_.size() + 1);
            owned_.append(value);
            patches_.push_back({.field_index_ = field_index, .offset_ = offset, .is_value_ = true});
        }
    }

    // Binary HTTP field names are lowercase on the wire (RFC 9113 §8.2.1, RFC 9114 §4.2).
    void add_lowercase(std::string_view name, std::string_view value) {
        const std::size_t field_index = nv_.size();
        const std::size_t offset = owned_.size();
        bool owned_name = false;
        const auto lower = http_lower_header_name(name, [this, offset, &owned_name](std::size_t size) {
            owned_name = true;
            reserve_geometric(owned_, offset + size);
            owned_.resize(offset + size);
            return owned_.data() + offset;
        });
        if (owned_name) {
            reserve_geometric(patches_, patches_.size() + 1);
            add({}, value, http_field_never_indexed(lower));
            nv_.back().namelen = name.size();
            patches_.push_back({.field_index_ = field_index, .offset_ = offset, .is_value_ = false});
        } else {
            add(lower, value);
        }
    }

    // Request validation is complete. The request and formatted length remain
    // borrowed until the native submit call copies the section.
    void prepare_regular_request(const http_request_head_view& request, std::optional<std::string_view> authority, std::string_view content_length) {
        const bool expect_continue = request.expectation_ == http_client_request_expectation::continue_;
        reserve(request.headers_.size() + 3U + static_cast<std::size_t>(authority.has_value()) + static_cast<std::size_t>(expect_continue) + static_cast<std::size_t>(!content_length.empty()));
        add(":method", request.method_);
        add(":scheme", request.scheme_);
        if (authority.has_value()) {
            add(":authority", *authority);
        }
        add(":path", request.target_);
        add_lowercase_fields(request.headers_);
        if (expect_continue) {
            add("expect", http_continue_expectation_token);
        }
        if (!content_length.empty()) {
            add("content-length", content_length);
        }
    }

    void prepare_connect_request(std::string_view authority, std::span<const http_header_view> headers) {
        reserve(headers.size() + 2);
        add(":method", "CONNECT");
        add(":authority", authority);
        add_lowercase_fields(headers);
    }

    void prepare_extended_connect_request(const http_request_head_view& request, std::string_view authority, std::string_view protocol) {
        reserve(request.headers_.size() + 5);
        add(":method", "CONNECT");
        add(":protocol", protocol);
        add(":scheme", request.scheme_);
        add(":authority", authority);
        add(":path", request.target_);
        add_lowercase_fields(request.headers_);
    }

    // Raw request trailers still need syntax and permission checks (RFC 9110
    // §6.5.1). The response section type already proves both.
    [[nodiscard]] bool prepare_trailers(std::span<const http_header_view> trailers, std::uint64_t limit) {
        auto budget = http_trailer_section_budget();
        return prepare_trailer_fields(trailers, limit, [&budget](const http_header_view& field) noexcept {
            return charge_http_request_trailer_field(budget, field.name(), field.value()) == http_request_trailer_status::accepted;
        });
    }

    [[nodiscard]] bool prepare_trailers(const http_response_trailer_section& trailers, std::uint64_t limit) {
        return prepare_trailer_fields(trailers.fields(), limit, [](const http_header_view&) noexcept {
            return true;
        });
    }

    // Materialize staged offsets into owned_ immediately before submission.
    // Already-lowercase, entirely borrowed sections need no second pass.
    [[nodiscard]] std::span<const nv_type> nv() noexcept {
        if (!patches_.empty()) {
            auto* const base = reinterpret_cast<std::uint8_t*>(owned_.data());
            for (const auto& patch : patches_) {
                auto& field = nv_[patch.field_index_];
                if (patch.is_value_) {
                    field.value = base + patch.offset_;
                } else {
                    field.name = base + patch.offset_;
                }
            }
        }
        return nv_;
    }

private:
    struct owned_patch final {
        std::size_t field_index_{0};
        std::size_t offset_{0};
        bool is_value_{false};
    };

    // The native descriptors use mutable non-null pointers even for empty views.
    [[nodiscard]] static std::uint8_t* native_bytes(std::string_view text) noexcept {
        return reinterpret_cast<std::uint8_t*>(const_cast<char*>(text.empty() ? "" : text.data()));
    }

    void add_lowercase_fields(std::span<const http_header_view> fields) {
        for (const auto& field : fields) {
            add_lowercase(field.name(), field.value());
        }
    }

    template <typename validator_type>
    [[nodiscard]] bool prepare_trailer_fields(std::span<const http_header_view> trailers, std::uint64_t limit, const validator_type& valid) {
        binary_field_section_size section_size(limit);
        for (const auto& field : trailers) {
            if (!valid(field) || !section_size.add(field.name(), field.value())) {
                return false;
            }
        }
        reserve(trailers.size());
        add_lowercase_fields(trailers);
        return true;
    }

    std::string owned_;
    std::vector<nv_type> nv_;
    std::vector<owned_patch> patches_;
};

}  // namespace ruvia::detail
