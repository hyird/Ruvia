#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp2/nghttp2.h>

#include "ruvia/byte_view.h"
#include "ruvia/http_status.h"

namespace ruvia::test {

enum class hpack_decode_status : std::uint8_t {
    accepted,
    compression_error,
    callback_rejected,
};

class hpack_decoder final {
public:
    hpack_decoder() :
        inflater_(create_inflater()) {}
    ~hpack_decoder() = default;
    hpack_decoder(const hpack_decoder&) = delete;
    hpack_decoder& operator=(const hpack_decoder&) = delete;
    hpack_decoder(hpack_decoder&&) noexcept = default;
    hpack_decoder& operator=(hpack_decoder&&) noexcept = default;

    void set_max_dynamic_table_size(std::uint32_t bytes) {
        const int rc = nghttp2_hd_inflate_change_table_size(inflater_.get(), bytes);
        if (rc == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc();
        }
        if (rc != 0) {
            throw std::invalid_argument("invalid HPACK dynamic table size");
        }
    }

    template <typename callback>
    [[nodiscard]] hpack_decode_status decode(std::string_view block, callback&& on_field) {
        bool rejected = false;
        const auto* cursor = reinterpret_cast<const std::uint8_t*>(block.data());
        std::size_t remaining = block.size();
        for (;;) {
            nghttp2_nv field{};
            int flags = 0;
            const auto consumed = nghttp2_hd_inflate_hd3(inflater_.get(), &field, &flags, cursor, remaining, 1);
            if (consumed < 0) {
                return hpack_decode_status::compression_error;
            }
            cursor += consumed;
            remaining -= static_cast<std::size_t>(consumed);
            if ((flags & NGHTTP2_HD_INFLATE_EMIT) != 0 && !rejected) {
                const auto name = field.namelen == 0 ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(field.name), field.namelen);
                const auto value = field.valuelen == 0 ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(field.value), field.valuelen);
                const bool never_indexed = (field.flags & NGHTTP2_NV_FLAG_NO_INDEX) != 0;
                const bool accepted = [&] {
                    if constexpr (std::invocable<callback&, std::string_view, std::string_view, bool>) {
                        return static_cast<bool>(std::invoke(on_field, name, value, never_indexed));
                    } else {
                        return static_cast<bool>(std::invoke(on_field, name, value));
                    }
                }();
                if (!accepted) {
                    rejected = true;
                }
            }
            if ((flags & NGHTTP2_HD_INFLATE_FINAL) != 0) {
                nghttp2_hd_inflate_end_headers(inflater_.get());
                break;
            }
            if ((flags & NGHTTP2_HD_INFLATE_EMIT) == 0 && remaining == 0) {
                break;
            }
        }
        return rejected ? hpack_decode_status::callback_rejected : hpack_decode_status::accepted;
    }

    template <typename bytes_type, typename callback>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view>)
    [[nodiscard]] hpack_decode_status decode(bytes_type&& block, callback&& on_field) {
        return decode(as_chars(byte_view(std::forward<bytes_type>(block))), std::forward<callback>(on_field));
    }

private:
    struct inflater_deleter final {
        void operator()(nghttp2_hd_inflater* ptr) const noexcept {
            nghttp2_hd_inflate_del(ptr);
        }
    };

    [[nodiscard]] static std::unique_ptr<nghttp2_hd_inflater, inflater_deleter> create_inflater() {
        nghttp2_hd_inflater* raw = nullptr;
        const int rc = nghttp2_hd_inflate_new(&raw);
        if (rc == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc();
        }
        if (rc != 0) {
            throw std::runtime_error("nghttp2_hd_inflate_new failed");
        }
        return std::unique_ptr<nghttp2_hd_inflater, inflater_deleter>(raw);
    }

    std::unique_ptr<nghttp2_hd_inflater, inflater_deleter> inflater_;
};

struct hpack_encoder final {
    static void encode_header(std::string& output, std::string_view name, std::string_view value) {
        // RFC 7541 §6.2.2 literal header field without indexing (new name).
        output.push_back('\0');
        append_integer(output, name.size());
        output.append(name);
        append_integer(output, value.size());
        output.append(value);
    }

    static void encode_status(std::string& output, http_status_code status) {
        const auto code = status.value();
        const std::array<char, 3> digits{
            static_cast<char>('0' + (code / 100U) % 10U),
            static_cast<char>('0' + (code / 10U) % 10U),
            static_cast<char>('0' + code % 10U),
        };
        encode_header(output, ":status", std::string_view(digits.data(), digits.size()));
    }

private:
    static void append_integer(std::string& output, std::size_t value) {
        if (value < 127U) {
            output.push_back(static_cast<char>(value));
            return;
        }
        output.push_back(static_cast<char>(127U));
        value -= 127U;
        while (value >= 128U) {
            output.push_back(static_cast<char>((value & 0x7fU) | 0x80U));
            value >>= 7U;
        }
        output.push_back(static_cast<char>(value));
    }
};

}  // namespace ruvia::test

#endif  // RUVIA_ENABLE_HTTP2
