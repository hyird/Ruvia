#pragma once

#include <concepts>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/http_header.h"
#include "ruvia/http_status.h"

namespace ruvia {

enum class hpack_header_block_end : std::uint8_t {
    more_fragments,
    end_headers,
};

enum class hpack_indexing_policy : std::uint8_t {
    allow_indexing,
    never_indexed,
};

template <typename callback>
concept hpack_field_callback = std::predicate<callback&, std::string_view, std::string_view> ||
    std::predicate<callback&, std::string_view, std::string_view, hpack_indexing_policy>;

namespace detail {
class hpack_decoder;
class hpack_encoder;

struct hpack_table_size_policy final {
    static constexpr std::uint32_t default_value = 0;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "HPACK dynamic table size must be in 0..4294967295";

    template <standard_integer integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::in_range<std::uint32_t>(value);
    }
};
}  // namespace detail

// 32-bit HPACK dynamic-table byte capacity (RFC 7541 section 6.3). Checked
// before narrowing so negative or wider integers cannot wrap into valid sizes.
class hpack_table_size final : public checked_integer<hpack_table_size, std::uint32_t, detail::hpack_table_size_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<hpack_table_size>);
static_assert(sizeof(hpack_table_size) == sizeof(std::uint32_t));

// nghttp2's inflater reports every malformed or truncated block as one
// decompression failure (RFC 7541 section 3.2 makes any of them a connection
// error), so the cause is not subdivided.
enum class hpack_decode_status : std::uint8_t {
    accepted,
    compression_error,
    callback_rejected,
};

// Stateful RFC 7541 decoder backed by nghttp2's HPACK inflater.
// Supports both complete blocks (`decode(block, cb)`) and CONTINUATION
// fragments (`decode(fragment, block_end, cb)`), plus `reset()` for reuse.
// Callbacks may take a third hpack_indexing_policy argument, never_indexed for
// a never-indexed literal (RFC 7541 section 6.2.3). A callback accepting both
// forms is called with two arguments.
// Callback rejection stops further callbacks for the current header block while
// still decoding the remaining bytes so the dynamic table stays synchronized.
// A compression error or allocation failure poisons the decoder until `reset()`.
class hpack_decoder final {
public:
    hpack_decoder();
    ~hpack_decoder();
    hpack_decoder(const hpack_decoder&) = delete;
    hpack_decoder& operator=(const hpack_decoder&) = delete;
    hpack_decoder(hpack_decoder&&) noexcept;
    hpack_decoder& operator=(hpack_decoder&&) noexcept;

    // Resets dynamic-table and fragment state to a fresh RFC 7541 decoder.
    // Throws std::logic_error if invoked inside a decode() callback.
    void reset();

    // Only between complete header blocks. During a callback or mid-fragment
    // sequence this throws std::logic_error before mutating state.
    void set_max_dynamic_table_size(hpack_table_size bytes);

    template <typename callback>
        requires hpack_field_callback<callback>
    [[nodiscard]] hpack_decode_status decode(byte_view fragment, hpack_header_block_end block_end, callback&& callback_value) {
        std::exception_ptr callback_failure;
        auto invocation = [&callback_value, &callback_failure](std::string_view name, std::string_view value, [[maybe_unused]] hpack_indexing_policy indexing) {
            if (callback_failure) {
                return true;
            }
            try {
                if constexpr (std::predicate<callback&, std::string_view, std::string_view>) {
                    return static_cast<bool>(std::invoke(callback_value, std::move(name), std::move(value)));
                } else {
                    return static_cast<bool>(std::invoke(callback_value, std::move(name), std::move(value), std::move(indexing)));
                }
            } catch (...) {
                callback_failure = std::current_exception();
                return true;
            }
        };
        using invocation_type = decltype(invocation);
        try {
            auto result_value = decode_with_callback(fragment, block_end, std::addressof(invocation), [](void* target, std::string_view name, std::string_view value, hpack_indexing_policy indexing) {
                return std::invoke(*static_cast<invocation_type*>(target), name, value, indexing);
            });
            if (callback_failure) {
                poison();
                std::rethrow_exception(callback_failure);
            }
            return result_value;
        } catch (...) {
            if (callback_failure) {
                poison();
                std::rethrow_exception(callback_failure);
            }
            throw;
        }
    }

    template <typename callback>
        requires hpack_field_callback<callback>
    [[nodiscard]] hpack_decode_status decode(std::string_view fragment, hpack_header_block_end block_end, callback&& callback_value) {
        return decode(as_bytes(fragment), block_end, std::forward<callback>(callback_value));
    }

    template <typename bytes_type, typename callback>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view> && hpack_field_callback<callback>)
    [[nodiscard]] hpack_decode_status decode(bytes_type&& block, callback&& callback_value) {
        return decode(byte_view(std::forward<bytes_type>(block)), hpack_header_block_end::end_headers, std::forward<callback>(callback_value));
    }

    template <typename callback>
        requires hpack_field_callback<callback>
    [[nodiscard]] hpack_decode_status decode(std::string_view block, callback&& callback_value) {
        return decode(as_bytes(block), hpack_header_block_end::end_headers, std::forward<callback>(callback_value));
    }

private:
    using header_callback_type = bool (*)(void*, std::string_view, std::string_view, hpack_indexing_policy);
    [[nodiscard]] hpack_decode_status decode_with_callback(byte_view fragment, hpack_header_block_end block_end, void* target, header_callback_type callback);
    void poison() noexcept;

    std::unique_ptr<detail::hpack_decoder> impl_;
};

// RFC 7541 HPACK encoder backed by nghttp2's deflater.
// Supports both stateful connection-scoped encoding (with configurable dynamic
// table size) and stateless single-field static helpers. Sensitive fields
// (authorization, proxy-authorization, cookie, set-cookie) are always marked
// never-indexed (RFC 7541 section 7.1.3).
class hpack_encoder final {
public:
    explicit hpack_encoder(hpack_table_size max_dynamic_table_bytes = hpack_table_size{0});
    ~hpack_encoder();
    hpack_encoder(const hpack_encoder&) = delete;
    hpack_encoder& operator=(const hpack_encoder&) = delete;
    hpack_encoder(hpack_encoder&&) noexcept;
    hpack_encoder& operator=(hpack_encoder&&) noexcept;

    void reset(hpack_table_size max_dynamic_table_bytes = hpack_table_size{0});
    void set_max_dynamic_table_size(hpack_table_size bytes);

    void encode_field(std::string& output, std::string_view name, std::string_view value, hpack_indexing_policy indexing = hpack_indexing_policy::allow_indexing);
    void encode_headers(std::string& output, argument_list<http_header_view> headers);
    void encode_status_field(std::string& output, http_status_code status);

    // Stateless zero-dynamic-table helpers: every encoded field is self-contained.
    static void encode_header(std::string& output, std::string_view name, std::string_view value);
    static void encode_status(std::string& output, http_status_code status);

private:
    std::unique_ptr<detail::hpack_encoder> impl_;
};

}  // namespace ruvia
