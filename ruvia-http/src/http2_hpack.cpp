#include "ruvia/http2_hpack.h"

#include <array>
#include <cstdint>
#include <exception>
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
            if (result == NGHTTP2_ERR_NOMEM) {
                memory_.rethrow_allocation_failure();
            }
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
        std::exception_ptr callback_failure;
        const auto* cursor = reinterpret_cast<const std::uint8_t*>(fragment.data());
        auto remaining = fragment.size();
        for (;;) {
            nghttp2_nv field{};
            int flags = 0;
            const auto consumed = nghttp2_hd_inflate_hd3(inflater_.get(), &field, &flags, cursor, remaining, end_headers ? 1 : 0);
            if (consumed < 0) {
                if (callback_failure) {
                    break;
                }
                phase_ = phase::poisoned;
                if (consumed == NGHTTP2_ERR_NOMEM) {
                    memory_.rethrow_allocation_failure();
                }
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
                    callback_failure = std::current_exception();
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
        if (callback_failure) {
            phase_ = phase::poisoned;
            std::rethrow_exception(callback_failure);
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
        if (result == NGHTTP2_ERR_NOMEM) {
            memory_.rethrow_allocation_failure();
        }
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
    explicit hpack_encoder(std::uint32_t max_dynamic_table_bytes, bool suppress_initial_zero_update = false) :
        memory_table_(make_c_library_mem_table<nghttp2_mem>(memory_)),
        deflater_(create_deflater(max_dynamic_table_bytes, suppress_initial_zero_update)) {}

    ~hpack_encoder() = default;
    hpack_encoder(const hpack_encoder&) = delete;
    hpack_encoder& operator=(const hpack_encoder&) = delete;

    void reset(std::uint32_t max_dynamic_table_bytes) {
        memory_.clear_allocation_failure();
        deflater_ = create_deflater(max_dynamic_table_bytes, false);
        poisoned_ = false;
    }

    void set_max_dynamic_table_size(std::uint32_t bytes) {
        if (poisoned_) {
            throw std::logic_error("HPACK encoder is poisoned until reset");
        }
        const int result = nghttp2_hd_deflate_change_table_size(deflater_.get(), bytes);
        if (result == NGHTTP2_ERR_NOMEM) {
            poisoned_ = true;
            memory_.rethrow_allocation_failure();
        }
        if (result != 0) {
            poisoned_ = true;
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
            if (encoded == NGHTTP2_ERR_NOMEM) {
                memory_.rethrow_allocation_failure();
            }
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

    [[nodiscard]] deflater_owner create_deflater(std::uint32_t max_dynamic_table_bytes, bool suppress_initial_zero_update) {
        nghttp2_hd_deflater* raw = nullptr;
        const int result = nghttp2_hd_deflate_new2(&raw, max_dynamic_table_bytes, &memory_table_);
        if (result == NGHTTP2_ERR_NOMEM) {
            memory_.rethrow_allocation_failure();
        }
        if (result != 0) {
            throw std::runtime_error("nghttp2 failed to create an HPACK deflater");
        }
        deflater_owner deflater(raw);
        // Stateless fields can be appended mid-block, where a size update is not allowed.
        if (suppress_initial_zero_update) {
            std::array<std::uint8_t, 8> announcement{};
            const auto primed = nghttp2_hd_deflate_hd2(deflater.get(), announcement.data(), announcement.size(), nullptr, 0);
            if (primed == NGHTTP2_ERR_NOMEM) {
                memory_.rethrow_allocation_failure();
            }
            if (primed < 0) {
                throw std::runtime_error("nghttp2 failed to prime the HPACK deflater");
            }
        }
        return deflater;
    }

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    deflater_owner deflater_;
    bool poisoned_{false};
};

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
    detail::hpack_encoder deflater(0, true);
    deflater.encode_one(output, name, value, false);
}

void hpack_encoder::encode_status(std::string& output, http_status_code status) {
    const auto token = detail::http_status_code_token(status);
    encode_header(output, ":status", detail::http_status_code_token_view(token));
}

}  // namespace ruvia
