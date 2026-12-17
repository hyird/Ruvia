#include "ruvia/http2_hpack.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp2/nghttp2.h>

#include "http_c_library_memory.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "ruvia/http_status.h"

namespace ruvia {
namespace detail {

class hpack_decoder final {
public:
    hpack_decoder() :
        memory_table_(make_c_library_mem_table<nghttp2_mem>(memory_)),
        inflater_(create_inflater()) {}
    ~hpack_decoder() = default;
    hpack_decoder(const hpack_decoder&) = delete;
    hpack_decoder& operator=(const hpack_decoder&) = delete;

    void reset() {
        if (phase_ == phase::decoding) {
            throw std::logic_error("HPACK decoder cannot reset during decoding");
        }
        memory_.clear_allocation_failure();
        inflater_ = create_inflater();
        phase_ = phase::ready;
    }

    void set_max_dynamic_table_size(std::uint32_t bytes) {
        if (phase_ == phase::poisoned) {
            throw std::logic_error("HPACK decoder is poisoned until reset");
        }
        if (phase_ != phase::ready) {
            throw std::logic_error("HPACK table size cannot change during decoding");
        }
        const int result = nghttp2_hd_inflate_change_table_size(inflater_.get(), bytes);
        if (result != 0) {
            phase_ = phase::poisoned;
            memory_.throw_if_nomem(result, NGHTTP2_ERR_NOMEM);
            throw std::invalid_argument("invalid HPACK dynamic table size");
        }
    }

    [[nodiscard]] hpack_decode_status decode(byte_view fragment, hpack_header_block_end block_end, void* target, bool (*callback)(void*, std::string_view, std::string_view, hpack_indexing_policy)) {
        if (block_end != hpack_header_block_end::more_fragments && block_end != hpack_header_block_end::end_headers) {
            throw std::invalid_argument("invalid HPACK header block end");
        }
        const bool end_headers = block_end == hpack_header_block_end::end_headers;
        if (phase_ == phase::decoding) {
            throw std::logic_error("nested HPACK decode on the same decoder");
        }
        if (phase_ == phase::poisoned) {
            return hpack_decode_status::compression_error;
        }

        bool rejected = phase_ == phase::rejected;
        phase_ = phase::decoding;
        c_callback_failure_slot callback_failure;
        const auto* cursor = reinterpret_cast<const std::uint8_t*>(fragment.data());
        auto remaining = fragment.size();
        for (;;) {
            nghttp2_nv field{};
            int flags = 0;
            const auto consumed = nghttp2_hd_inflate_hd3(inflater_.get(), &field, &flags, cursor, remaining, end_headers ? 1 : 0);
            if (consumed < 0) {
                if (callback_failure.has_failure()) {
                    break;
                }
                phase_ = phase::poisoned;
                memory_.throw_if_nomem(consumed, NGHTTP2_ERR_NOMEM);
                return hpack_decode_status::compression_error;
            }
            cursor += consumed;
            remaining -= static_cast<std::size_t>(consumed);
            const bool emitted = (flags & NGHTTP2_HD_INFLATE_EMIT) != 0;
            if (emitted && !rejected) {
                const auto indexing = (field.flags & NGHTTP2_NV_FLAG_NO_INDEX) != 0 ? hpack_indexing_policy::never_indexed : hpack_indexing_policy::allow_indexing;
                try {
                    rejected = !callback(target, field_text(field.name, field.namelen), field_text(field.value, field.valuelen), indexing);
                } catch (...) {
                    // Drain without calling user code again. The wrapper may now
                    // own a different inflater, so settle on this state alone.
                    callback_failure.record_current();
                    rejected = true;
                }
            }
            if ((flags & NGHTTP2_HD_INFLATE_FINAL) != 0) {
                nghttp2_hd_inflate_end_headers(inflater_.get());
                break;
            }
            if (!end_headers && remaining == 0 && !emitted) {
                break;
            }
        }
        if (callback_failure.has_failure()) {
            phase_ = phase::poisoned;
            callback_failure.rethrow_if_failed();
        }
        if (end_headers) {
            phase_ = phase::ready;
        } else {
            phase_ = rejected ? phase::rejected : phase::continuing;
        }
        return rejected ? hpack_decode_status::callback_rejected : hpack_decode_status::accepted;
    }

private:
    enum class phase : std::uint8_t {
        ready,
        decoding,
        continuing,
        rejected,
        poisoned,
    };

    [[nodiscard]] static std::string_view field_text(const std::uint8_t* bytes, std::size_t size) noexcept {
        return size == 0 ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(bytes), size);
    }

    struct inflater_deleter final {
        void operator()(nghttp2_hd_inflater* inflater) const noexcept {
            nghttp2_hd_inflate_del(inflater);
        }
    };
    using inflater_owner = std::unique_ptr<nghttp2_hd_inflater, inflater_deleter>;

    [[nodiscard]] inflater_owner create_inflater() {
        nghttp2_hd_inflater* inflater = nullptr;
        const int result = nghttp2_hd_inflate_new2(&inflater, &memory_table_);
        memory_.throw_if_nomem(result, NGHTTP2_ERR_NOMEM);
        if (result != 0) {
            throw std::runtime_error("nghttp2 failed to create an HPACK inflater");
        }
        return inflater_owner(inflater);
    }

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    inflater_owner inflater_;
    phase phase_{phase::ready};
};

class hpack_encoder final {
public:
    explicit hpack_encoder(std::uint32_t max_dynamic_table_bytes) :
        memory_table_(make_c_library_mem_table<nghttp2_mem>(memory_)),
        deflater_(create_deflater(max_dynamic_table_bytes)) {}

    ~hpack_encoder() = default;
    hpack_encoder(const hpack_encoder&) = delete;
    hpack_encoder& operator=(const hpack_encoder&) = delete;

    void reset(std::uint32_t max_dynamic_table_bytes) {
        memory_.clear_allocation_failure();
        deflater_ = create_deflater(max_dynamic_table_bytes);
        poisoned_ = false;
    }

    void set_max_dynamic_table_size(std::uint32_t bytes) {
        if (poisoned_) {
            throw std::logic_error("HPACK encoder is poisoned until reset");
        }
        const int result = nghttp2_hd_deflate_change_table_size(deflater_.get(), bytes);
        if (result != 0) {
            poisoned_ = true;
            memory_.throw_if_nomem(result, NGHTTP2_ERR_NOMEM);
            throw std::invalid_argument("invalid HPACK encoder dynamic table size");
        }
    }

    void encode_nv(std::string& output, const nghttp2_nv* fields, std::size_t count) {
        if (poisoned_) {
            throw std::logic_error("HPACK encoder is poisoned until reset");
        }
        const auto bound = nghttp2_hd_deflate_bound(deflater_.get(), fields, count);
        if (bound > output.max_size() - output.size()) {
            throw std::length_error("HPACK block exceeds the output size limit");
        }
        const auto previous_size = output.size();
        output.resize(previous_size + bound);
        const auto encoded = nghttp2_hd_deflate_hd2(deflater_.get(), reinterpret_cast<std::uint8_t*>(output.data() + previous_size), bound, fields, count);
        if (encoded < 0) {
            output.resize(previous_size);
            poisoned_ = true;
            memory_.throw_if_nomem(encoded, NGHTTP2_ERR_NOMEM);
            throw std::length_error("nghttp2 rejected the HPACK field block");
        }
        output.resize(previous_size + static_cast<std::size_t>(encoded));
    }

    void encode_one(std::string& output, std::string_view name, std::string_view value, bool never_index) {
        std::string owned_name;
        std::string owned_value;
        if (http_text_aliases_string(name, output)) {
            owned_name.assign(name);
            name = owned_name;
        }
        if (http_text_aliases_string(value, output)) {
            owned_value.assign(value);
            value = owned_value;
        }
        const auto field = make_nv(name, value, never_index);
        encode_nv(output, &field, 1);
    }

    void encode_block(std::string& output, std::span<const http_header_view> headers) {
        std::string aliased_storage;
        http_header_descriptor_storage<nghttp2_nv> storage;
        storage.reserve(headers.size());
        std::size_t aliased_bytes = 0;
        const auto count_aliased = [&](std::string_view text) {
            if (http_text_aliases_string(text, output)) {
                if (text.size() > aliased_storage.max_size() - aliased_bytes) {
                    throw std::length_error("aliased HPACK fields exceed the storage size limit");
                }
                aliased_bytes += text.size();
            }
        };
        for (const auto& header : headers) {
            const auto name = header.name();
            const auto value = header.value();
            count_aliased(name);
            count_aliased(value);
            storage.append(make_nv(name, value));
        }
        const auto fields = storage.mutable_view();
        if (aliased_bytes != 0) {
            aliased_storage.reserve(aliased_bytes);
            const auto preserve = [&](std::string_view text, std::uint8_t*& pointer) {
                if (http_text_aliases_string(text, output)) {
                    const auto offset = aliased_storage.size();
                    aliased_storage.append(text);
                    pointer = reinterpret_cast<std::uint8_t*>(aliased_storage.data() + offset);
                }
            };
            for (std::size_t index = 0; index < fields.size(); ++index) {
                preserve(headers[index].name(), fields[index].name);
                preserve(headers[index].value(), fields[index].value);
            }
        }
        encode_nv(output, fields.empty() ? nullptr : fields.data(), fields.size());
    }

private:
    [[nodiscard]] static nghttp2_nv make_nv(std::string_view name, std::string_view value, bool never_index = false) noexcept {
        const bool sensitive = never_index || classify_http_field_name(name).never_indexed();
        return {
            .name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())),
            .value = reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())),
            .namelen = name.size(),
            .valuelen = value.size(),
            .flags = static_cast<std::uint8_t>(sensitive ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE),
        };
    }

    struct deflater_deleter final {
        void operator()(nghttp2_hd_deflater* deflater) const noexcept {
            nghttp2_hd_deflate_del(deflater);
        }
    };
    using deflater_owner = std::unique_ptr<nghttp2_hd_deflater, deflater_deleter>;

    [[nodiscard]] deflater_owner create_deflater(std::uint32_t max_dynamic_table_bytes) {
        nghttp2_hd_deflater* raw = nullptr;
        const int result = nghttp2_hd_deflate_new2(&raw, max_dynamic_table_bytes, &memory_table_);
        memory_.throw_if_nomem(result, NGHTTP2_ERR_NOMEM);
        if (result != 0) {
            throw std::runtime_error("nghttp2 failed to create an HPACK deflater");
        }
        return deflater_owner(raw);
    }

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    deflater_owner deflater_;
    bool poisoned_{false};
};

// RFC 7541 Appendix A static table (1-based indices 1..61).
struct hpack_static_entry final {
    std::string_view name_;
    std::string_view value_;
};

inline constexpr std::array<hpack_static_entry, 61> hpack_static_table{{
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
}};

struct hpack_static_match final {
    std::uint8_t name_index_{0};
    std::uint8_t exact_index_{0};
};

[[nodiscard]] constexpr hpack_static_match find_hpack_static_entry(std::string_view name, std::string_view value) noexcept {
    hpack_static_match match;
    if (name.empty()) {
        return match;
    }
    const char first = name[0];
    for (std::size_t index = 0; index < hpack_static_table.size(); ++index) {
        const auto& entry = hpack_static_table[index];
        if (entry.name_.size() != name.size() || entry.name_[0] != first || entry.name_ != name) {
            continue;
        }
        const auto one_based = static_cast<std::uint8_t>(index + 1);
        if (match.name_index_ == 0) {
            match.name_index_ = one_based;
        }
        if (entry.value_ == value) {
            match.exact_index_ = one_based;
            break;
        }
    }
    return match;
}

// RFC 7541 §5.1 integer encoding byte count for an N-bit prefix (1 <= N <= 8).
[[nodiscard]] constexpr std::size_t hpack_integer_encoded_size(std::uint8_t prefix_bits, std::size_t value) noexcept {
    const auto max_prefix = static_cast<std::size_t>((1U << prefix_bits) - 1U);
    if (value < max_prefix) {
        return 1;
    }
    value -= max_prefix;
    std::size_t bytes = 2;
    while (value >= 128U) {
        value >>= 7U;
        ++bytes;
    }
    return bytes;
}

inline void append_hpack_integer(std::string& output, std::uint8_t prefix_mask, std::uint8_t prefix_bits, std::size_t value) {
    const auto max_prefix = static_cast<std::size_t>((1U << prefix_bits) - 1U);
    if (value < max_prefix) {
        output.push_back(static_cast<char>(prefix_mask | static_cast<std::uint8_t>(value)));
        return;
    }
    output.push_back(static_cast<char>(prefix_mask | static_cast<std::uint8_t>(max_prefix)));
    value -= max_prefix;
    while (value >= 128U) {
        output.push_back(static_cast<char>((value & 0x7fU) | 0x80U));
        value >>= 7U;
    }
    output.push_back(static_cast<char>(value));
}

struct hpack_huffman_code final {
    std::uint32_t code_;
    std::uint8_t bits_;
};

// RFC 7541 Appendix B static Huffman code table.
constexpr std::array<hpack_huffman_code, 256> hpack_huffman_table = {{
    {0x00001ff8U, 13U},
    {0x007fffd8U, 23U},
    {0x0fffffe2U, 28U},
    {0x0fffffe3U, 28U},
    {0x0fffffe4U, 28U},
    {0x0fffffe5U, 28U},
    {0x0fffffe6U, 28U},
    {0x0fffffe7U, 28U},
    {0x0fffffe8U, 28U},
    {0x00ffffeaU, 24U},
    {0x3ffffffcU, 30U},
    {0x0fffffe9U, 28U},
    {0x0fffffeaU, 28U},
    {0x3ffffffdU, 30U},
    {0x0fffffebU, 28U},
    {0x0fffffecU, 28U},
    {0x0fffffedU, 28U},
    {0x0fffffeeU, 28U},
    {0x0fffffefU, 28U},
    {0x0ffffff0U, 28U},
    {0x0ffffff1U, 28U},
    {0x0ffffff2U, 28U},
    {0x3ffffffeU, 30U},
    {0x0ffffff3U, 28U},
    {0x0ffffff4U, 28U},
    {0x0ffffff5U, 28U},
    {0x0ffffff6U, 28U},
    {0x0ffffff7U, 28U},
    {0x0ffffff8U, 28U},
    {0x0ffffff9U, 28U},
    {0x0ffffffaU, 28U},
    {0x0ffffffbU, 28U},
    {0x00000014U, 6U},
    {0x000003f8U, 10U},
    {0x000003f9U, 10U},
    {0x00000ffaU, 12U},
    {0x00001ff9U, 13U},
    {0x00000015U, 6U},
    {0x000000f8U, 8U},
    {0x000007faU, 11U},
    {0x000003faU, 10U},
    {0x000003fbU, 10U},
    {0x000000f9U, 8U},
    {0x000007fbU, 11U},
    {0x000000faU, 8U},
    {0x00000016U, 6U},
    {0x00000017U, 6U},
    {0x00000018U, 6U},
    {0x00000000U, 5U},
    {0x00000001U, 5U},
    {0x00000002U, 5U},
    {0x00000019U, 6U},
    {0x0000001aU, 6U},
    {0x0000001bU, 6U},
    {0x0000001cU, 6U},
    {0x0000001dU, 6U},
    {0x0000001eU, 6U},
    {0x0000001fU, 6U},
    {0x0000005cU, 7U},
    {0x000000fbU, 8U},
    {0x00007ffcU, 15U},
    {0x00000020U, 6U},
    {0x00000ffbU, 12U},
    {0x000003fcU, 10U},
    {0x00001ffaU, 13U},
    {0x00000021U, 6U},
    {0x0000005dU, 7U},
    {0x0000005eU, 7U},
    {0x0000005fU, 7U},
    {0x00000060U, 7U},
    {0x00000061U, 7U},
    {0x00000062U, 7U},
    {0x00000063U, 7U},
    {0x00000064U, 7U},
    {0x00000065U, 7U},
    {0x00000066U, 7U},
    {0x00000067U, 7U},
    {0x00000068U, 7U},
    {0x00000069U, 7U},
    {0x0000006aU, 7U},
    {0x0000006bU, 7U},
    {0x0000006cU, 7U},
    {0x0000006dU, 7U},
    {0x0000006eU, 7U},
    {0x0000006fU, 7U},
    {0x00000070U, 7U},
    {0x00000071U, 7U},
    {0x00000072U, 7U},
    {0x000000fcU, 8U},
    {0x00000073U, 7U},
    {0x000000fdU, 8U},
    {0x00001ffbU, 13U},
    {0x0007fff0U, 19U},
    {0x00001ffcU, 13U},
    {0x00003ffcU, 14U},
    {0x00000022U, 6U},
    {0x00007ffdU, 15U},
    {0x00000003U, 5U},
    {0x00000023U, 6U},
    {0x00000004U, 5U},
    {0x00000024U, 6U},
    {0x00000005U, 5U},
    {0x00000025U, 6U},
    {0x00000026U, 6U},
    {0x00000027U, 6U},
    {0x00000006U, 5U},
    {0x00000074U, 7U},
    {0x00000075U, 7U},
    {0x00000028U, 6U},
    {0x00000029U, 6U},
    {0x0000002aU, 6U},
    {0x00000007U, 5U},
    {0x0000002bU, 6U},
    {0x00000076U, 7U},
    {0x0000002cU, 6U},
    {0x00000008U, 5U},
    {0x00000009U, 5U},
    {0x0000002dU, 6U},
    {0x00000077U, 7U},
    {0x00000078U, 7U},
    {0x00000079U, 7U},
    {0x0000007aU, 7U},
    {0x0000007bU, 7U},
    {0x00007ffeU, 15U},
    {0x000007fcU, 11U},
    {0x00003ffdU, 14U},
    {0x00001ffdU, 13U},
    {0x0ffffffcU, 28U},
    {0x000fffe6U, 20U},
    {0x003fffd2U, 22U},
    {0x000fffe7U, 20U},
    {0x000fffe8U, 20U},
    {0x003fffd3U, 22U},
    {0x003fffd4U, 22U},
    {0x003fffd5U, 22U},
    {0x007fffd9U, 23U},
    {0x003fffd6U, 22U},
    {0x007fffdaU, 23U},
    {0x007fffdbU, 23U},
    {0x007fffdcU, 23U},
    {0x007fffddU, 23U},
    {0x007fffdeU, 23U},
    {0x00ffffebU, 24U},
    {0x007fffdfU, 23U},
    {0x00ffffecU, 24U},
    {0x00ffffedU, 24U},
    {0x003fffd7U, 22U},
    {0x007fffe0U, 23U},
    {0x00ffffeeU, 24U},
    {0x007fffe1U, 23U},
    {0x007fffe2U, 23U},
    {0x007fffe3U, 23U},
    {0x007fffe4U, 23U},
    {0x001fffdcU, 21U},
    {0x003fffd8U, 22U},
    {0x007fffe5U, 23U},
    {0x003fffd9U, 22U},
    {0x007fffe6U, 23U},
    {0x007fffe7U, 23U},
    {0x00ffffefU, 24U},
    {0x003fffdaU, 22U},
    {0x001fffddU, 21U},
    {0x000fffe9U, 20U},
    {0x003fffdbU, 22U},
    {0x003fffdcU, 22U},
    {0x007fffe8U, 23U},
    {0x007fffe9U, 23U},
    {0x001fffdeU, 21U},
    {0x007fffeaU, 23U},
    {0x003fffddU, 22U},
    {0x003fffdeU, 22U},
    {0x00fffff0U, 24U},
    {0x001fffdfU, 21U},
    {0x003fffdfU, 22U},
    {0x007fffebU, 23U},
    {0x007fffecU, 23U},
    {0x001fffe0U, 21U},
    {0x001fffe1U, 21U},
    {0x003fffe0U, 22U},
    {0x001fffe2U, 21U},
    {0x007fffedU, 23U},
    {0x003fffe1U, 22U},
    {0x007fffeeU, 23U},
    {0x007fffefU, 23U},
    {0x000fffeaU, 20U},
    {0x003fffe2U, 22U},
    {0x003fffe3U, 22U},
    {0x003fffe4U, 22U},
    {0x007ffff0U, 23U},
    {0x003fffe5U, 22U},
    {0x003fffe6U, 22U},
    {0x007ffff1U, 23U},
    {0x03ffffe0U, 26U},
    {0x03ffffe1U, 26U},
    {0x000fffebU, 20U},
    {0x0007fff1U, 19U},
    {0x003fffe7U, 22U},
    {0x007ffff2U, 23U},
    {0x003fffe8U, 22U},
    {0x01ffffecU, 25U},
    {0x03ffffe2U, 26U},
    {0x03ffffe3U, 26U},
    {0x03ffffe4U, 26U},
    {0x07ffffdeU, 27U},
    {0x07ffffdfU, 27U},
    {0x03ffffe5U, 26U},
    {0x00fffff1U, 24U},
    {0x01ffffedU, 25U},
    {0x0007fff2U, 19U},
    {0x001fffe3U, 21U},
    {0x03ffffe6U, 26U},
    {0x07ffffe0U, 27U},
    {0x07ffffe1U, 27U},
    {0x03ffffe7U, 26U},
    {0x07ffffe2U, 27U},
    {0x00fffff2U, 24U},
    {0x001fffe4U, 21U},
    {0x001fffe5U, 21U},
    {0x03ffffe8U, 26U},
    {0x03ffffe9U, 26U},
    {0x0ffffffdU, 28U},
    {0x07ffffe3U, 27U},
    {0x07ffffe4U, 27U},
    {0x07ffffe5U, 27U},
    {0x000fffecU, 20U},
    {0x00fffff3U, 24U},
    {0x000fffedU, 20U},
    {0x001fffe6U, 21U},
    {0x003fffe9U, 22U},
    {0x001fffe7U, 21U},
    {0x001fffe8U, 21U},
    {0x007ffff3U, 23U},
    {0x003fffeaU, 22U},
    {0x003fffebU, 22U},
    {0x01ffffeeU, 25U},
    {0x01ffffefU, 25U},
    {0x00fffff4U, 24U},
    {0x00fffff5U, 24U},
    {0x03ffffeaU, 26U},
    {0x007ffff4U, 23U},
    {0x03ffffebU, 26U},
    {0x07ffffe6U, 27U},
    {0x03ffffecU, 26U},
    {0x03ffffedU, 26U},
    {0x07ffffe7U, 27U},
    {0x07ffffe8U, 27U},
    {0x07ffffe9U, 27U},
    {0x07ffffeaU, 27U},
    {0x07ffffebU, 27U},
    {0x0ffffffeU, 28U},
    {0x07ffffecU, 27U},
    {0x07ffffedU, 27U},
    {0x07ffffeeU, 27U},
    {0x07ffffefU, 27U},
    {0x07fffff0U, 27U},
    {0x03ffffeeU, 26U},
}};

struct hpack_string_plan final {
    std::size_t payload_bytes_{0};
    bool huffman_{false};
};

[[nodiscard]] constexpr hpack_string_plan plan_hpack_string(std::string_view text) noexcept {
    std::uint64_t total_bits = 0;
    for (const char ch : text) {
        total_bits += hpack_huffman_table[static_cast<unsigned char>(ch)].bits_;
    }
    const std::uint64_t huffman_bytes = (total_bits + 7U) / 8U;
    if (huffman_bytes < text.size()) {
        return {.payload_bytes_ = static_cast<std::size_t>(huffman_bytes), .huffman_ = true};
    }
    return {.payload_bytes_ = text.size(), .huffman_ = false};
}

inline void append_hpack_string(std::string& output, std::string_view text, hpack_string_plan plan) {
    if (!plan.huffman_) {
        // RFC 7541 §5.2: H=0 (raw octets), 7-bit length prefix.
        append_hpack_integer(output, 0x00U, 7, text.size());
        output.append(text);
        return;
    }
    // RFC 7541 §5.2: H=1 (Huffman-encoded octets), 7-bit length prefix.
    append_hpack_integer(output, 0x80U, 7, plan.payload_bytes_);
    std::uint64_t accumulator = 0;
    unsigned bits = 0;
    for (const char ch : text) {
        const auto entry = hpack_huffman_table[static_cast<unsigned char>(ch)];
        accumulator = (accumulator << entry.bits_) | entry.code_;
        bits += entry.bits_;
        while (bits >= 8U) {
            bits -= 8U;
            output.push_back(static_cast<char>((accumulator >> bits) & 0xffU));
        }
    }
    if (bits > 0U) {
        const unsigned pad = 8U - bits;
        const auto final_byte = static_cast<std::uint8_t>(((accumulator << pad) | ((std::uint64_t{1} << pad) - 1U)) & 0xffU);
        output.push_back(static_cast<char>(final_byte));
    }
}

[[nodiscard]] constexpr std::uint8_t hpack_static_status_index(std::uint16_t status) noexcept {
    switch (status) {
        case 200:
            return 8;
        case 204:
            return 9;
        case 206:
            return 10;
        case 304:
            return 11;
        case 400:
            return 12;
        case 404:
            return 13;
        case 500:
            return 14;
        default:
            return 0;
    }
}

}  // namespace detail

hpack_decoder::hpack_decoder() :
    impl_(std::make_unique<detail::hpack_decoder>()) {}
hpack_decoder::~hpack_decoder() = default;
hpack_decoder::hpack_decoder(hpack_decoder&&) noexcept = default;
hpack_decoder& hpack_decoder::operator=(hpack_decoder&&) noexcept = default;

void hpack_decoder::reset() {
    impl_->reset();
}

void hpack_decoder::set_max_dynamic_table_size(hpack_table_size bytes_value) {
    impl_->set_max_dynamic_table_size(bytes_value.value());
}

hpack_decode_status hpack_decoder::decode_with_callback(byte_view fragment, hpack_header_block_end block_end, void* target, header_callback_type callback_value) {
    return impl_->decode(fragment, block_end, target, callback_value);
}

hpack_encoder::hpack_encoder(hpack_table_size max_dynamic_table_bytes) :
    impl_(std::make_unique<detail::hpack_encoder>(max_dynamic_table_bytes.value())) {}
hpack_encoder::~hpack_encoder() = default;
hpack_encoder::hpack_encoder(hpack_encoder&&) noexcept = default;
hpack_encoder& hpack_encoder::operator=(hpack_encoder&&) noexcept = default;

void hpack_encoder::reset(hpack_table_size max_dynamic_table_bytes) {
    impl_->reset(max_dynamic_table_bytes.value());
}

void hpack_encoder::set_max_dynamic_table_size(hpack_table_size bytes) {
    impl_->set_max_dynamic_table_size(bytes.value());
}

void hpack_encoder::encode_field(std::string& output, std::string_view name, std::string_view value, hpack_indexing_policy indexing) {
    if (indexing != hpack_indexing_policy::allow_indexing && indexing != hpack_indexing_policy::never_indexed) {
        throw std::invalid_argument("invalid HPACK indexing policy");
    }
    impl_->encode_one(output, name, value, indexing == hpack_indexing_policy::never_indexed);
}

void hpack_encoder::encode_headers(std::string& output, argument_list<http_header_view> headers) {
    impl_->encode_block(output, headers.span());
}

void hpack_encoder::encode_status_field(std::string& output, http_status_code status) {
    const auto token = detail::http_status_code_token(status);
    impl_->encode_one(output, ":status", detail::http_status_code_token_view(token), false);
}

void hpack_encoder::encode_header(std::string& output, std::string_view name, std::string_view value) {
    // RFC 7541 §7.1.3: sensitive fields always use never-indexed literals.
    const bool never_index = detail::classify_http_field_name(name).never_indexed();
    const auto match = detail::find_hpack_static_entry(name, value);
    if (!never_index && match.exact_index_ != 0) {
        if (output.size() == output.max_size()) {
            throw std::length_error("HPACK block exceeds the output size limit");
        }
        // RFC 7541 §6.1: Indexed Header Field Representation (1xxxxxxx).
        output.push_back(static_cast<char>(0x80U | match.exact_index_));
        return;
    }

    std::size_t encoded_size = detail::hpack_integer_encoded_size(4, match.name_index_);
    if (encoded_size > output.max_size() - output.size()) {
        throw std::length_error("HPACK block exceeds the output size limit");
    }
    const auto add_checked = [&output, &encoded_size](std::size_t bytes) {
        if (bytes > output.max_size() - output.size() - encoded_size) {
            throw std::length_error("HPACK block exceeds the output size limit");
        }
        encoded_size += bytes;
    };
    const auto name_plan = match.name_index_ == 0 ? detail::plan_hpack_string(name) : detail::hpack_string_plan{};
    const auto value_plan = detail::plan_hpack_string(value);
    if (match.name_index_ == 0) {
        add_checked(detail::hpack_integer_encoded_size(7, name_plan.payload_bytes_));
        add_checked(name_plan.payload_bytes_);
    }
    add_checked(detail::hpack_integer_encoded_size(7, value_plan.payload_bytes_));
    add_checked(value_plan.payload_bytes_);

    // Preserve inputs that alias output (including its NUL terminator) before mutating output.
    std::string owned_name;
    std::string owned_value;
    if (match.name_index_ == 0 && detail::http_text_aliases_string(name, output)) {
        owned_name.assign(name);
        name = owned_name;
    }
    if (detail::http_text_aliases_string(value, output)) {
        owned_value.assign(value);
        value = owned_value;
    }

    output.reserve(output.size() + encoded_size);
    // RFC 7541 §6.2.2 (without indexing: 0000xxxx) / §6.2.3 (never indexed: 0001xxxx).
    const std::uint8_t prefix_mask = never_index ? std::uint8_t{0x10U} : std::uint8_t{0x00U};
    detail::append_hpack_integer(output, prefix_mask, 4, match.name_index_);
    if (match.name_index_ == 0) {
        detail::append_hpack_string(output, name, name_plan);
    }
    detail::append_hpack_string(output, value, value_plan);
}

void hpack_encoder::encode_status(std::string& output, http_status_code status) {
    if (const auto static_index = detail::hpack_static_status_index(status.value()); static_index != 0) {
        if (output.size() == output.max_size()) {
            throw std::length_error("HPACK block exceeds the output size limit");
        }
        output.push_back(static_cast<char>(0x80U | static_index));
        return;
    }
    const auto token = detail::http_status_code_token(status);
    const auto token_view = detail::http_status_code_token_view(token);
    const auto token_plan = detail::plan_hpack_string(token_view);
    const std::size_t encoded_size = 2 + token_plan.payload_bytes_;
    if (encoded_size > output.max_size() - output.size()) {
        throw std::length_error("HPACK block exceeds the output size limit");
    }
    output.reserve(output.size() + encoded_size);
    // Static index 8 is ":status"; literal without indexing (0000 1000 = 0x08).
    output.push_back(static_cast<char>(0x08U));
    detail::append_hpack_string(output, token_view, token_plan);
}

}  // namespace ruvia
