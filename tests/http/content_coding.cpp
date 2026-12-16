#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decode_step.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_transfer_coding.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"

namespace content_coding_tests {

using namespace ruvia::test;

using ruvia::http_content_encoder;

namespace {

class codec_test_allocation_error final : public std::bad_alloc {
public:
    [[nodiscard]] const char* what() const noexcept override {
        return "codec test allocation failure";
    }
};

struct codec_allocation_probe final {
    std::size_t live_bytes_{0};
    std::size_t allocations_{0};
    std::size_t fail_after_{(std::numeric_limits<std::size_t>::max)()};

    static void* allocate(std::size_t bytes, std::size_t alignment, void* context) {
        auto& self = *static_cast<codec_allocation_probe*>(context);
        if (self.allocations_ == self.fail_after_) {
            throw codec_test_allocation_error();
        }
        void* pointer = ::operator new(bytes, std::align_val_t{alignment});
        ++self.allocations_;
        self.live_bytes_ += bytes;
        return pointer;
    }

    static void deallocate(void* pointer, std::size_t bytes, std::size_t alignment, void* context) noexcept {
        auto& self = *static_cast<codec_allocation_probe*>(context);
        self.live_bytes_ -= bytes;
        ::operator delete(pointer, bytes, std::align_val_t{alignment});
    }

    [[nodiscard]] ruvia::http_codec_allocation_callbacks callbacks() noexcept {
        return {this, &allocate, &deallocate};
    }
};

[[nodiscard]] std::optional<http_content_decode_error> append_content_decoded(ruvia::http_content_decoder& decoder, std::string_view input, std::string& output, std::size_t scratch_bytes = 3) {
    std::array<char, 17> scratch;
    for (;;) {
        const auto step = decoder.decode(input, std::span(scratch).first(scratch_bytes));
        EXPECT_LE(step.consumed_bytes(), input.size());
        input.remove_prefix(step.consumed_bytes());
        if (const auto* bytes = step.get_if<ruvia::decode_output>()) {
            EXPECT_FALSE(bytes->bytes().empty());
            EXPECT_LE(bytes->bytes().size(), scratch_bytes);
            output.append(bytes->text());
            continue;
        }
        if (const auto* failure = step.get_if<ruvia::http_content_decode_failure>()) {
            return failure->error();
        }
        EXPECT_TRUE(input.empty());
        return std::nullopt;
    }
}

static_assert(std::is_constructible_v<ruvia::decode_output, std::string_view>);
static_assert(std::is_constructible_v<ruvia::decode_output, const std::string&>);
static_assert(!std::is_constructible_v<ruvia::decode_output, std::string&&>);
static_assert(!std::is_constructible_v<ruvia::decode_output, const std::string&&>);
static_assert(!std::is_constructible_v<ruvia::decode_output, std::initializer_list<char>>);

template <typename input_type>
concept content_decoder_accepts_input = requires(ruvia::http_content_decoder& decoder, input_type&& input, std::span<char> scratch) {
    decoder.decode(std::forward<input_type>(input), scratch);
};

static_assert(!content_decoder_accepts_input<std::string>);
static_assert(!content_decoder_accepts_input<const std::string>);
static_assert(!content_decoder_accepts_input<const std::initializer_list<char>&>);
static_assert(content_decoder_accepts_input<const std::string&>);
static_assert(content_decoder_accepts_input<std::string_view>);

template <typename pool_type>
concept can_lease_encoder = requires(pool_type&& pool) {
    std::forward<pool_type>(pool).acquire_encoder(http_content_coding::gzip);
};

static_assert(!can_lease_encoder<ruvia::http_content_codecs>);

}  // namespace

TEST(RuviaHttpPublicApi, identity_content_decoder_borrows_input_without_touching_scratch) {
    const std::string input = "identity";
    ruvia::http_content_decoder decoder(http_content_coding::identity, {.max_decoded_bytes_ = input.size()});
    std::array<char, 3> scratch{'k', 'e', 'p'};
    const auto step = decoder.decode(input, scratch);
    ASSERT_TRUE(step.holds<ruvia::decode_output>());
    EXPECT_EQ(step.consumed_bytes(), scratch.size());
    const auto bytes = step.get_if<ruvia::decode_output>()->text();
    EXPECT_EQ(bytes.data(), input.data());
    EXPECT_EQ(bytes, "ide");
    EXPECT_EQ((std::string_view(scratch.data(), scratch.size())), "kep");
}

TEST(RuviaHttpPublicApi, content_decoder_keeps_buffer_errors_terminal) {
    ruvia::http_content_decoder decoder(http_content_coding::gzip, {});
    auto wire = gzip_compress("body");
    EXPECT_THROW((void)decoder.decode(wire, {}), std::invalid_argument);
    EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);

    decoder.reset();
    EXPECT_THROW((void)decoder.decode(wire, std::span<char>(wire)), std::invalid_argument);
    EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
    EXPECT_TRUE(decoder.finish_input().holds<ruvia::http_content_decode_failure>());
}

TEST(RuviaHttpPublicApi, decoder_constructors_reject_unsupported_codings_before_native_allocation) {
    ruvia::http_codec_memory exhausted(0);
    constexpr auto unknown = static_cast<http_content_coding>(255);
    EXPECT_THROW((void)ruvia::http_content_decoder(unknown, {.memory_ = &exhausted}), std::invalid_argument);

    constexpr std::array codings{http_content_coding::brotli, http_content_coding::gzip};
    EXPECT_THROW((void)ruvia::http_transfer_coding_stack_decoder(codings, ruvia::protocol_byte_limit::unlimited(), &exhausted), std::invalid_argument);
}

TEST(RuviaHttpPublicApi, content_decoder_fragments_input_output_and_resets_every_coding) {
    const std::string plain = std::string(257, 's') + " streaming payload";
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto wire = encode_http_content(coding, plain, {.max_encoded_bytes_ = plain.size() + 256});
        ASSERT_TRUE(wire.has_value());
        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size()});
        EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
        for (const std::size_t fragment_bytes : {1U, 7U}) {
            std::string output;
            for (std::size_t offset = 0; offset < wire->size(); offset += fragment_bytes) {
                EXPECT_FALSE(append_content_decoded(decoder, std::string_view(*wire).substr(offset, fragment_bytes), output, 1).has_value());
            }
            const auto end = decoder.finish_input();
            EXPECT_TRUE(end.holds<ruvia::decode_complete>());
            EXPECT_EQ(output, plain);
            EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);
            std::array<char, 1> scratch;
            const auto replay = decoder.decode("not another representation", scratch);
            EXPECT_TRUE(replay.holds<ruvia::decode_complete>());
            EXPECT_EQ(replay.consumed_bytes(), 0U);
            decoder.reset();
            EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
        }
    }
}

TEST(RuviaHttpPublicApi, content_decoder_enforces_exact_cumulative_output_limit) {
    const std::string plain(512, 'b');
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto wire = encode_http_content(coding, plain, {.max_encoded_bytes_ = plain.size() + 256});
        ASSERT_TRUE(wire.has_value());
        for (const auto cap : {std::size_t{0}, plain.size() - 1, plain.size()}) {
            ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = cap});
            std::string output;
            const auto error = append_content_decoded(decoder, *wire, output, 17);
            EXPECT_LE(output.size(), cap);
            if (cap == plain.size()) {
                EXPECT_FALSE(error.has_value());
                const auto end = decoder.finish_input();
                EXPECT_TRUE(end.holds<ruvia::decode_complete>());
                EXPECT_EQ(output, plain);
            } else {
                ASSERT_TRUE(error.has_value());
                EXPECT_EQ(*error, http_content_decode_error::decoded_size_exceeded);
                EXPECT_EQ(output, plain.substr(0, cap));
                EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
                const auto end = decoder.finish_input();
                EXPECT_TRUE(end.holds<ruvia::http_content_decode_failure>());
            }
        }
        const auto empty = encode_http_content(coding, {}, {.max_encoded_bytes_ = 256});
        ASSERT_TRUE(empty.has_value());
        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = 0});
        std::string output;
        EXPECT_FALSE(append_content_decoded(decoder, *empty, output).has_value());
        const auto end = decoder.finish_input();
        EXPECT_TRUE(end.holds<ruvia::decode_complete>());
        EXPECT_TRUE(output.empty());
    }
}

TEST(RuviaHttpPublicApi, content_decoder_eof_rejects_truncation_and_failure_is_resettable) {
    const std::string plain(512, 't');
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto wire = encode_http_content(coding, plain, {.max_encoded_bytes_ = 1024});
        ASSERT_TRUE(wire.has_value());
        ASSERT_GT(wire->size(), 1U);
        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size()});
        std::string output;
        const auto error = append_content_decoded(decoder, std::string_view(*wire).substr(0, wire->size() - 1), output);
        if (error.has_value()) {
            EXPECT_EQ(*error, http_content_decode_error::invalid_content);
        }
        const auto end = decoder.finish_input();
        ASSERT_TRUE(end.holds<ruvia::http_content_decode_failure>());
        EXPECT_EQ(end.get_if<ruvia::http_content_decode_failure>()->error(), http_content_decode_error::invalid_content);
        EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
        std::array<char, 1> scratch;
        const auto replay = decoder.decode(*wire, scratch);
        EXPECT_TRUE(replay.holds<ruvia::http_content_decode_failure>());
        EXPECT_EQ(replay.consumed_bytes(), 0U);
        decoder.reset();
        output.clear();
        EXPECT_FALSE(append_content_decoded(decoder, *wire, output).has_value());
        const auto finished = decoder.finish_input();
        EXPECT_TRUE(finished.holds<ruvia::decode_complete>());
        EXPECT_EQ(output, plain);
        decoder.reset();
        const auto empty = decoder.finish_input();
        EXPECT_TRUE(empty.holds<ruvia::decode_complete>());
    }
}

TEST(RuviaHttpPublicApi, content_decoder_concatenates_only_gzip_and_zstd) {
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto first = encode_http_content(coding, "first", {.max_encoded_bytes_ = 256});
        const auto second = encode_http_content(coding, "second", {.max_encoded_bytes_ = 256});
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(second.has_value());
        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = 11});
        std::string output;
        const auto error = append_content_decoded(decoder, *first + *second, output);
        if (coding == http_content_coding::gzip || coding == http_content_coding::zstd) {
            EXPECT_FALSE(error.has_value());
            const auto end = decoder.finish_input();
            EXPECT_TRUE(end.holds<ruvia::decode_complete>());
            EXPECT_EQ(output, "firstsecond");
            decoder.reset();
            output.clear();
            EXPECT_FALSE(append_content_decoded(decoder, *first, output).has_value());
            EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
            EXPECT_FALSE(append_content_decoded(decoder, *second, output).has_value());
            const auto fragmented_end = decoder.finish_input();
            EXPECT_TRUE(fragmented_end.holds<ruvia::decode_complete>());
            EXPECT_EQ(output, "firstsecond");
        } else {
            ASSERT_TRUE(error.has_value());
            EXPECT_EQ(*error, http_content_decode_error::invalid_content);
        }
    }
}

TEST(RuviaHttpPublicApi, content_decoder_skips_zstd_metadata_between_fragmented_frames) {
    // RFC 8878 §3.1.2: little-endian magic and payload length, then metadata.
    constexpr std::string_view metadata("\x50\x2a\x4d\x18\x04\x00\x00\x00note", 12);
    constexpr std::string_view empty_metadata("\x5f\x2a\x4d\x18\x00\x00\x00\x00", 8);
    const auto first = zstd_compress("first-");
    const auto empty = zstd_compress({});
    const auto last = zstd_compress("second");
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(empty.empty());
    ASSERT_FALSE(last.empty());
    std::string wire(metadata);
    wire.append(first).append(empty_metadata).append(empty).append(last).append(metadata);
    EXPECT_EQ(decoded(http_content_coding::zstd, wire, 12), "first-second");

    ruvia::http_content_decoder decoder(http_content_coding::zstd, {.max_decoded_bytes_ = 12});
    std::string output;
    for (const char& byte : wire) {
        ASSERT_FALSE(append_content_decoded(decoder, std::string_view(&byte, 1), output, 1).has_value());
    }
    EXPECT_EQ(output, "first-second");
    EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
    EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_complete>());

    ruvia::http_content_decoder metadata_only(http_content_coding::zstd, {.max_decoded_bytes_ = 0});
    output.clear();
    for (const char& byte : empty_metadata) {
        ASSERT_FALSE(append_content_decoded(metadata_only, std::string_view(&byte, 1), output, 1).has_value());
    }
    EXPECT_TRUE(output.empty());
    EXPECT_TRUE(metadata_only.finish_input().holds<ruvia::decode_complete>());
}

TEST(RuviaHttpPublicApi, content_decoder_consumes_every_gzip_member_through_eof) {
    using namespace std::string_view_literals;
    constexpr auto empty_member =
        "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\x03\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00"sv;
    // Independent gzip member for "Abc!": optional header fields with FHCRC,
    // Z_SYNC_FLUSH after "A", and Z_FULL_FLUSH after "bc".
    constexpr auto flushed_member =
        "\x1f\x8b\x08\x1e\x00\x00\x00\x00\x00\xff\x06\x00\x53\x54\x02\x00"
        "\x7a\x21\x74\x69\x6e\x79\x2e\x74\x78\x74\x00\x66\x69\x78\x74\x75"
        "\x72\x65\x00\xa4\x39\x72\x04\x00\x00\x00\xff\xff\x4a\x4a\x06\x00"
        "\x00\x00\xff\xff\x53\x04\x00\x30\xd7\x06\x4b\x04\x00\x00\x00"sv;
    constexpr auto short_member =
        "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\x63\x88\x02\x00\x15\xaa"
        "\x67\xca\x02\x00\x00\x00"sv;
    constexpr auto plain = "Abc!\0Z"sv;

    std::string wire;
    for (const auto member : {empty_member, empty_member, flushed_member, empty_member, short_member, empty_member, empty_member}) {
        wire.append(member);
    }
    const std::string_view input = wire;
    EXPECT_EQ(decoded(http_content_coding::gzip, input, plain.size()), plain);
    ruvia::http_content_decoder decoder(http_content_coding::gzip, {.max_decoded_bytes_ = plain.size()});
    for (std::size_t fragment_bytes = 1; fragment_bytes <= input.size(); ++fragment_bytes) {
        SCOPED_TRACE(fragment_bytes);
        std::string output;
        for (std::size_t offset = 0; offset < input.size(); offset += fragment_bytes) {
            ASSERT_FALSE(append_content_decoded(decoder, input.substr(offset, fragment_bytes), output, 1).has_value());
            ASSERT_EQ(decoder.state(), ruvia::codec_state::active);
        }
        EXPECT_EQ(output, plain);
        const auto end = decoder.finish_input();
        ASSERT_TRUE(end.holds<ruvia::decode_complete>());
        EXPECT_EQ(end.consumed_bytes(), 0U);
        decoder.reset();
    }
}

TEST(RuviaHttpPublicApi, content_codec_budget_and_callbacks_release_all_native_memory) {
    const std::string plain(512, 'm');
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto wire = encode_http_content(coding, plain, {.max_encoded_bytes_ = 1024});
        ASSERT_TRUE(wire.has_value());
        codec_allocation_probe probe;
        ruvia::http_codec_memory memory(32 * 1024 * 1024, probe.callbacks());
        {
            http_content_encoder encoder(coding, {.memory_ = &memory});
            ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &memory});
            EXPECT_GT(memory.live_bytes(), 0U);
            EXPECT_GT(probe.live_bytes_, 0U);
            std::string encoded;
            encoder.write(plain, encoded);
            encoder.finish(encoded);
            std::string output;
            EXPECT_FALSE(append_content_decoded(decoder, encoded, output).has_value());
            const auto end = decoder.finish_input();
            EXPECT_TRUE(end.holds<ruvia::decode_complete>());
            EXPECT_EQ(output, plain);
            encoder.reset();
            decoder.reset();
        }
        EXPECT_EQ(memory.live_bytes(), 0U);
        EXPECT_EQ(probe.live_bytes_, 0U);
        ruvia::http_codec_memory exhausted(0);
        EXPECT_THROW((void)http_content_encoder(coding, {.memory_ = &exhausted}), std::bad_alloc);
        EXPECT_EQ(exhausted.live_bytes(), 0U);
        EXPECT_THROW((void)ruvia::http_content_decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &exhausted}), std::bad_alloc);
        EXPECT_EQ(exhausted.live_bytes(), 0U);
        const auto buffered = decode_http_content(coding, *wire, {.max_decoded_bytes_ = plain.size(), .memory_ = &memory});
        ASSERT_TRUE(buffered.has_value());
        EXPECT_EQ(*buffered, plain);
        EXPECT_EQ(memory.live_bytes(), 0U);
    }
}

TEST(RuviaHttpPublicApi, content_codec_c_boundary_rethrows_original_allocator_exception) {
    const std::string plain(512, 'f');
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto wire = encode_http_content(coding, plain, {.max_encoded_bytes_ = 1024});
        ASSERT_TRUE(wire.has_value());
        for (const bool encode : {false, true}) {
            codec_allocation_probe baseline;
            {
                ruvia::http_codec_memory memory(32 * 1024 * 1024, baseline.callbacks());
                if (encode) {
                    http_content_encoder encoder(coding, {.memory_ = &memory});
                    std::string output;
                    encoder.write(plain, output);
                    encoder.finish(output);
                } else {
                    ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &memory});
                    std::string output;
                    EXPECT_FALSE(append_content_decoded(decoder, *wire, output).has_value());
                }
            }
            ASSERT_GT(baseline.allocations_, 0U);
            for (const auto fail_after : {std::size_t{0}, baseline.allocations_ - 1}) {
                codec_allocation_probe probe;
                probe.fail_after_ = fail_after;
                ruvia::http_codec_memory memory(32 * 1024 * 1024, probe.callbacks());
                bool caught_original = false;
                try {
                    if (encode) {
                        http_content_encoder encoder(coding, {.memory_ = &memory});
                        std::string output;
                        encoder.write(plain, output);
                        encoder.finish(output);
                    } else {
                        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &memory});
                        std::string output;
                        (void)append_content_decoded(decoder, *wire, output);
                    }
                } catch (const codec_test_allocation_error&) {
                    caught_original = true;
                }
                EXPECT_TRUE(caught_original);
                EXPECT_EQ(memory.live_bytes(), 0U);
                EXPECT_EQ(probe.live_bytes_, 0U);
            }
        }
    }
}

TEST(RuviaHttpPublicApi, content_codec_shared_request_budget_is_not_per_instance) {
    std::size_t encoder_bytes = 0;
    {
        ruvia::http_codec_memory measuring;
        http_content_encoder encoder(http_content_coding::gzip, {.memory_ = &measuring});
        encoder_bytes = measuring.live_bytes();
    }
    ASSERT_GT(encoder_bytes, 0U);
    ruvia::http_codec_memory memory(encoder_bytes);
    {
        http_content_encoder first(http_content_coding::gzip, {.memory_ = &memory});
        EXPECT_EQ(memory.live_bytes(), encoder_bytes);
        EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.memory_ = &memory}), std::bad_alloc);
        EXPECT_EQ(memory.live_bytes(), encoder_bytes);
    }
    EXPECT_EQ(memory.live_bytes(), 0U);
}

TEST(RuviaHttpPublicApi, shared_codec_budget_reserves_pending_allocator_requests) {
    std::size_t encoder_bytes = 0;
    {
        ruvia::http_codec_memory measuring;
        http_content_encoder encoder(http_content_coding::gzip, {.memory_ = &measuring});
        encoder_bytes = measuring.live_bytes();
    }
    struct allocator_context {
        ruvia::http_codec_memory* memory_{nullptr};
        bool attempted_{false};
        bool denied_{false};
    } context;
    const ruvia::http_codec_allocation_callbacks callbacks{
        .context_ = &context,
        .allocate_ = [](std::size_t bytes, std::size_t alignment, void* opaque) -> void* {
        auto& state = *static_cast<allocator_context*>(opaque);
        if (!std::exchange(state.attempted_, true)) {
            try {
                http_content_encoder nested(http_content_coding::gzip, {.memory_ = state.memory_});
            } catch (const std::bad_alloc&) {
                state.denied_ = true;
            }
        }
        return ::operator new(bytes, std::align_val_t{alignment});
    },
        .deallocate_ = [](void* pointer, std::size_t bytes, std::size_t alignment, void*) noexcept {
        ::operator delete(pointer, bytes, std::align_val_t{alignment});
    },
    };
    ruvia::http_codec_memory memory(encoder_bytes, callbacks);
    context.memory_ = &memory;
    {
        http_content_encoder encoder(http_content_coding::gzip, {.memory_ = &memory});
        EXPECT_TRUE(context.denied_);
        EXPECT_EQ(memory.live_bytes(), encoder_bytes);
    }
    EXPECT_EQ(memory.live_bytes(), 0U);
}

TEST(RuviaHttpPublicApi, content_encoder_keeps_one_shot_and_streaming_representations_separate) {
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip}) {
        SCOPED_TRACE(static_cast<int>(coding));
        http_content_encoder encoder(coding);
        std::string output;
        encoder.write("prefix", output, true);
        EXPECT_THROW((void)encoder.encode("suffix", {.max_encoded_bytes_ = 1024}), std::logic_error);
        ASSERT_EQ(encoder.state(), ruvia::codec_state::active);
        encoder.write("suffix", output);
        encoder.finish(output);
        EXPECT_EQ(decoded(coding, output, 12), "prefixsuffix");

        encoder.reset();
        encoder.write({}, output);
        const auto encoded = encoder.encode("fresh", {.max_encoded_bytes_ = 1024});
        ASSERT_TRUE(encoded.has_value());
        EXPECT_EQ(decoded(coding, *encoded, 5), "fresh");
    }
}

TEST(RuviaHttpPublicApi, content_encoder_accepts_coding_specific_levels_and_preserves_them_on_reset) {
    const std::string plain(512, 'l');
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const std::array levels = coding == http_content_coding::brotli ? std::array{0, 5, 11} : (coding == http_content_coding::zstd ? std::array{-3, 1, 5} : std::array{-1, 0, 9});
        for (const int level : levels) {
            const ruvia::http_content_encoder_options options{.compression_level_ = level};
            const auto expected = encode_http_content(coding, plain, {.max_encoded_bytes_ = 2048}, options);
            ASSERT_TRUE(expected.has_value());
            EXPECT_EQ(decoded(coding, *expected, plain.size()), plain);
            std::string first_output;
            http_content_encoder encoder(coding, options);
            for (unsigned iteration = 0; iteration != 2; ++iteration) {
                std::string output;
                encoder.write(std::string_view(plain).substr(0, 11), output);
                encoder.write(std::string_view(plain).substr(11), output);
                encoder.finish(output);
                if (iteration == 0) {
                    first_output = output;
                } else {
                    EXPECT_EQ(output, first_output);
                }
                EXPECT_EQ(decoded(coding, output, plain.size()), plain);
                EXPECT_EQ(encoder.state(), ruvia::codec_state::finished);
                encoder.reset();
                EXPECT_EQ(encoder.state(), ruvia::codec_state::active);
            }
        }
    }
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        EXPECT_THROW((void)http_content_encoder(coding, {.compression_level_ = (std::numeric_limits<int>::max)()}), std::invalid_argument);
    }
    EXPECT_THROW((void)http_content_encoder(http_content_coding::identity, {.compression_level_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.compression_level_ = -2}), std::invalid_argument);
    EXPECT_THROW((void)http_content_encoder(http_content_coding::brotli, {.compression_level_ = -1}), std::invalid_argument);
}

TEST(RuviaHttpPublicApi, content_decoder_late_native_budget_failure_is_terminal_and_releases_memory) {
    const std::string plain(512, 'q');
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto wire = encode_http_content(coding, plain, {.max_encoded_bytes_ = 1024});
        ASSERT_TRUE(wire.has_value());
        std::size_t initial_bytes = 0;
        {
            ruvia::http_codec_memory measuring;
            ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &measuring});
            initial_bytes = measuring.live_bytes();
        }
        ASSERT_GT(initial_bytes, 0U);
        codec_allocation_probe probe;
        ruvia::http_codec_memory memory(initial_bytes, probe.callbacks());
        {
            ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &memory});
            std::string output;
            EXPECT_THROW((void)append_content_decoded(decoder, *wire, output), std::bad_alloc);
            EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
            decoder.reset();
            EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
            const auto empty = decoder.finish_input();
            EXPECT_TRUE(empty.holds<ruvia::decode_complete>());
        }
        EXPECT_EQ(memory.live_bytes(), 0U);
        EXPECT_EQ(probe.live_bytes_, 0U);
    }
}

TEST(Ruvia, http_content_coding_field_mapping_is_protocol_generic) {
    const auto check_coding = [&](std::string_view value, http_content_coding expected) {
        const auto parsed_value = parse_http_content_coding(value);
        EXPECT_TRUE(parsed_value.invalid() == nullptr);
        EXPECT_TRUE(parsed_value.unsupported() == nullptr);
        EXPECT_EQ(parsed_value.codings().size(), 1U);
        if (!parsed_value.codings().empty()) {
            EXPECT_TRUE(parsed_value.codings().front() == expected);
        }
    };
    check_coding("gzip", http_content_coding::gzip);
    check_coding("x-gzip", http_content_coding::gzip);
    check_coding("X-GZIP", http_content_coding::gzip);
    check_coding("GZIP", http_content_coding::gzip);
    check_coding("  br ", http_content_coding::brotli);
    check_coding("zstd", http_content_coding::zstd);
    check_coding("deflate", http_content_coding::deflate);
    for (const std::string_view value : {std::string_view(""), std::string_view("identity"), std::string_view("IDENTITY, identity")}) {
        const auto empty = parse_http_content_coding(value);
        EXPECT_TRUE(empty.invalid() == nullptr);
        EXPECT_TRUE(empty.unsupported() == nullptr);
        EXPECT_TRUE(empty.codings().empty());
    }

    constexpr std::array mappings{
        std::pair{http_content_coding::identity, std::string_view("identity")},
        std::pair{http_content_coding::gzip, std::string_view("gzip")},
        std::pair{http_content_coding::deflate, std::string_view("deflate")},
        std::pair{http_content_coding::brotli, std::string_view("br")},
        std::pair{http_content_coding::zstd, std::string_view("zstd")},
    };
    for (const auto& [coding, token] : mappings) {
        EXPECT_EQ(ruvia::http_content_coding_token(coding), token);
        const auto parsed_value = parse_http_content_coding(token);
        if (coding == http_content_coding::identity) {
            EXPECT_TRUE(parsed_value.codings().empty());
        } else {
            EXPECT_EQ(parsed_value.codings().size(), 1U);
            EXPECT_TRUE(parsed_value.codings().front() == coding);
        }
        EXPECT_TRUE(ruvia::parse_http_content_coding_token(token) == coding);
    }
    EXPECT_TRUE(ruvia::parse_http_content_coding_token("X-GZIP") == http_content_coding::gzip);
    EXPECT_TRUE(ruvia::parse_http_content_coding_token("BR") == http_content_coding::brotli);
    EXPECT_TRUE(!ruvia::parse_http_content_coding_token("compress").has_value());
    EXPECT_TRUE(!ruvia::parse_http_content_coding_token("").has_value());

    const auto unsupported = parse_http_content_coding("compress");
    const auto stacked = parse_http_content_coding("gzip, br");
    EXPECT_TRUE(unsupported.invalid() == nullptr);
    EXPECT_TRUE(unsupported.unsupported() != nullptr);
    EXPECT_TRUE(stacked.invalid() == nullptr);
    EXPECT_TRUE(stacked.unsupported() == nullptr);
    EXPECT_EQ(stacked.codings().size(), 2U);
    EXPECT_TRUE(stacked.codings()[0] == http_content_coding::gzip);
    EXPECT_TRUE(stacked.codings()[1] == http_content_coding::brotli);

    for (const std::string_view value : {"gzip;level=9", "bad coding", "gzip/deflate"}) {
        const auto invalid = parse_http_content_coding(value);
        EXPECT_TRUE(invalid.unsupported() == nullptr);
        EXPECT_TRUE(invalid.invalid() != nullptr);
        if (invalid.invalid() != nullptr) {
            EXPECT_EQ(invalid.invalid()->status(), ruvia::http_status::bad_request);
        }
    }
}

TEST(Ruvia, http_content_coding_field_bounds_the_coding_stack) {
    std::string value("identity");
    for (std::size_t index = 0; index < ruvia::max_content_codings; ++index) {
        value += ", gzip, identity";
    }
    const auto bounded = parse_http_content_coding(value);
    EXPECT_TRUE(bounded.unsupported() == nullptr);
    EXPECT_EQ(bounded.codings().size(), ruvia::max_content_codings);

    value += ", identity";
    const auto still_bounded = parse_http_content_coding(value);
    EXPECT_TRUE(still_bounded.unsupported() == nullptr);
    EXPECT_EQ(still_bounded.codings().size(), ruvia::max_content_codings);

    value += ", gzip";
    const auto oversized = parse_http_content_coding(value);
    EXPECT_TRUE(oversized.invalid() == nullptr);
    EXPECT_TRUE(oversized.unsupported() != nullptr);
    if (oversized.unsupported() != nullptr) {
        EXPECT_TRUE(oversized.unsupported()->depth_exceeded());
    }
    EXPECT_TRUE(oversized.codings().empty());

    const auto oversized_unknown_only = parse_http_content_coding("x1, x2, x3, x4, x5, x6, x7, x8, x9");
    EXPECT_TRUE(oversized_unknown_only.invalid() == nullptr);
    EXPECT_TRUE(oversized_unknown_only.unsupported() != nullptr);
    if (oversized_unknown_only.unsupported() != nullptr) {
        EXPECT_TRUE(oversized_unknown_only.unsupported()->depth_exceeded());
    }

    const auto eight_known_plus_unknown = parse_http_content_coding("gzip, gzip, gzip, gzip, gzip, gzip, gzip, gzip, x-custom");
    EXPECT_TRUE(eight_known_plus_unknown.invalid() == nullptr);
    EXPECT_TRUE(eight_known_plus_unknown.unsupported() != nullptr);
    if (eight_known_plus_unknown.unsupported() != nullptr) {
        EXPECT_TRUE(eight_known_plus_unknown.unsupported()->depth_exceeded());
    }
    value += ", bad coding";
    const auto malformed = parse_http_content_coding(value);
    EXPECT_TRUE(malformed.invalid() != nullptr);

    // identity stages transform nothing but still observe the decoded limit.
    constexpr std::array identity_stack{http_content_coding::identity, http_content_coding::identity};
    const auto identity = decode_http_content(identity_stack, "plain", {.max_decoded_bytes_ = 5});
    EXPECT_TRUE(identity.has_value());
    if (identity) {
        EXPECT_EQ(std::string_view(*identity), std::string_view("plain"));
    }
    const auto oversized_identity = decode_http_content(identity_stack, "plain", {.max_decoded_bytes_ = 4});
    EXPECT_FALSE(oversized_identity.has_value());
    if (!oversized_identity) {
        EXPECT_TRUE(oversized_identity.error() == ruvia::http_content_decode_error::decoded_size_exceeded);
    }

    const auto gzip = encode_http_content(http_content_coding::gzip, "a", {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(gzip);
    constexpr std::array outer_identity{http_content_coding::gzip, http_content_coding::identity};
    const auto oversized_outer = decode_http_content(outer_identity, *gzip, {.max_decoded_bytes_ = 1});
    ASSERT_FALSE(oversized_outer);
    EXPECT_EQ(oversized_outer.error(), http_content_decode_error::decoded_size_exceeded);
}

TEST(Ruvia, http_zstd_content_rejects_window_above_rfc9659_limit) {
    const std::string plain(9 * 1024 * 1024, 'w');
    const std::string encoded = zstd_compress_with_window(plain, 24);
    EXPECT_TRUE(!encoded.empty());
    EXPECT_TRUE(decode_error(http_content_coding::zstd, encoded, plain.size()) == http_content_decode_error::invalid_content);

    auto conformant = encode_http_content(http_content_coding::zstd, plain, {.max_encoded_bytes_ = plain.size()});
    EXPECT_TRUE(conformant.has_value());
    if (conformant.has_value()) {
        EXPECT_EQ(decoded(http_content_coding::zstd, *conformant, plain.size()), plain);
    }
}

TEST(Ruvia, http_content_encode_enforces_exact_cap_without_partial_output) {
    const std::string input(2048, 'e');
    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        const auto full = encode_http_content(coding, input, {.max_encoded_bytes_ = input.size()});
        EXPECT_TRUE(full.has_value());
        if (!full.has_value()) {
            continue;
        }
        const auto encoded_size = full->size();
        EXPECT_TRUE(encoded_size > 1);

        const auto exact = encode_http_content(coding, input, {.max_encoded_bytes_ = encoded_size});
        EXPECT_TRUE(exact.has_value());
        if (exact.has_value()) {
            EXPECT_EQ(exact->size(), encoded_size);
        }

        const auto too_small = encode_http_content(coding, input, {.max_encoded_bytes_ = encoded_size - 1});
        ASSERT_FALSE(too_small.has_value());
        EXPECT_EQ(too_small.error(), ruvia::http_content_encode_error::encoded_size_exceeded);
        const auto zero_empty = encode_http_content(coding, {}, {.max_encoded_bytes_ = 0});
        ASSERT_FALSE(zero_empty.has_value());
        EXPECT_EQ(zero_empty.error(), ruvia::http_content_encode_error::encoded_size_exceeded);
        const auto zero_input = encode_http_content(coding, input, {.max_encoded_bytes_ = 0});
        ASSERT_FALSE(zero_input.has_value());
        EXPECT_EQ(zero_input.error(), ruvia::http_content_encode_error::encoded_size_exceeded);
    }

    const auto identity = encode_http_content(http_content_coding::identity, "identity", {.max_encoded_bytes_ = 8});
    EXPECT_TRUE(identity.has_value());
    if (identity.has_value()) {
        EXPECT_EQ(std::string_view(*identity), std::string_view("identity"));
    }
    const auto identity_too_large = encode_http_content(http_content_coding::identity, "identity", {.max_encoded_bytes_ = 0});
    ASSERT_FALSE(identity_too_large.has_value());
    EXPECT_EQ(identity_too_large.error(), ruvia::http_content_encode_error::encoded_size_exceeded);
    const auto empty_identity = encode_http_content(http_content_coding::identity, {}, {.max_encoded_bytes_ = 0});
    EXPECT_TRUE(empty_identity.has_value() && empty_identity->empty());
}

TEST(Ruvia, http_content_encode_round_trips_across_output_block_boundaries) {
    for (const std::size_t size : {std::size_t{0}, std::size_t{8191}, std::size_t{8192}, std::size_t{8193}, std::size_t{65537}, std::size_t{(4u << 20) + 1}}) {
        std::string input;
        input.reserve(size);
        std::uint32_t state_value = 0x12345678;
        for (std::size_t i = 0; i < size; ++i) {
            state_value ^= state_value << 13;
            state_value ^= state_value >> 17;
            state_value ^= state_value << 5;
            input.push_back(static_cast<char>(state_value >> 24));
        }
        for (const auto coding : {http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd}) {
            const auto full = encode_http_content(coding, input, {.max_encoded_bytes_ = size * 2 + 1024});
            EXPECT_TRUE(full.has_value());
            if (!full.has_value()) {
                continue;
            }
            const auto bytes_value = std::string_view(*full);
            EXPECT_TRUE(!bytes_value.empty());
            EXPECT_EQ(decoded(coding, bytes_value, input.size()), input);
            if (size >= 8192) {
                EXPECT_TRUE(bytes_value.size() > 8192);
            }
            const auto exact = encode_http_content(coding, input, {.max_encoded_bytes_ = bytes_value.size()});
            EXPECT_TRUE(exact.has_value());
            if (exact.has_value()) {
                EXPECT_EQ(std::string_view(*exact), bytes_value);
            }
            if (!bytes_value.empty()) {
                const auto too_small = encode_http_content(coding, input, {.max_encoded_bytes_ = bytes_value.size() - 1});
                EXPECT_TRUE(!too_small.has_value());
            }
        }
    }
}

TEST(Ruvia, http_content_encoder_rejects_writes_after_finish) {
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd}) {
        http_content_encoder encoder(coding);
        std::string output;
        encoder.write("body", output);
        output.clear();
        encoder.finish(output);
        output.clear();
        bool rejected = false;
        try {
            encoder.write("late body", output);
        } catch (const std::logic_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        EXPECT_TRUE(output.empty());
        encoder.finish(output);
        EXPECT_TRUE(output.empty());
    }
}

TEST(Ruvia, http_content_encoder_accepts_empty_flushes_between_chunks) {
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        std::string encoded;
        http_content_encoder encoder(coding);
        encoder.write({}, encoded, true);
        encoder.write({}, encoded, true);
        encoder.write("first", encoded, true);
        encoder.write({}, encoded, true);
        encoder.write({}, encoded, true);
        encoder.write("second", encoded, true);
        encoder.write({}, encoded, true);
        encoder.write({}, encoded, true);
        encoder.finish(encoded);
        EXPECT_EQ(decoded(coding, encoded, 11), std::string("firstsecond"));
    }
}

TEST(RuviaHttpPublicApi, content_encoder_flush_exposes_pending_input_before_finish) {
    constexpr std::string_view prefix = "before:";
    constexpr std::string_view tail = ":after";
    std::string plain(prefix);
    std::uint32_t random = 0x12345678;
    for (std::size_t i = 0; i < 256 * 1024 + 17; ++i) {
        random = random * 1664525U + 1013904223U;
        plain.push_back(static_cast<char>(random >> 24));
    }
    for (const auto coding : {http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd}) {
        SCOPED_TRACE(ruvia::http_content_coding_token(coding));
        http_content_encoder encoder(coding, {.compression_level_ = coding == http_content_coding::gzip ? std::optional{0} : std::nullopt});
        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = plain.size() + tail.size()});
        std::string encoded;
        std::string output;

        encoder.write(prefix, encoded);
        encoder.write({}, encoded, true);
        ASSERT_FALSE(append_content_decoded(decoder, encoded, output, 17).has_value());
        EXPECT_EQ(output, prefix);
        EXPECT_EQ(decoder.state(), ruvia::codec_state::active);

        encoded.clear();
        encoder.write(std::string_view(plain).substr(prefix.size()), encoded, true);
        for (std::size_t offset = 0; offset < encoded.size(); offset += 97) {
            ASSERT_FALSE(append_content_decoded(decoder, std::string_view(encoded).substr(offset, 97), output, 17).has_value());
        }
        EXPECT_EQ(output, plain);
        EXPECT_EQ(decoder.state(), ruvia::codec_state::active);

        encoded.clear();
        encoder.write(tail, encoded);
        encoder.finish(encoded);
        ASSERT_FALSE(append_content_decoded(decoder, encoded, output, 17).has_value());
        EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_complete>());
        EXPECT_EQ(output, plain + std::string(tail));
    }
}

TEST(RuviaHttpPublicApi, content_encoder_finishes_an_empty_stream_after_flushes) {
    for (const auto coding : {http_content_coding::brotli, http_content_coding::zstd}) {
        SCOPED_TRACE(ruvia::http_content_coding_token(coding));
        http_content_encoder encoder(coding);
        std::string encoded;
        encoder.write({}, encoded, true);
        encoder.write({}, encoded, true);
        encoder.finish(encoded);
        ASSERT_FALSE(encoded.empty());

        ruvia::http_content_decoder decoder(coding, {.max_decoded_bytes_ = 0});
        std::string output;
        for (const char& byte : encoded) {
            ASSERT_FALSE(append_content_decoded(decoder, std::string_view(&byte, 1), output, 1).has_value());
        }
        EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_complete>());
        EXPECT_TRUE(output.empty());
    }
}

TEST(Ruvia, http_brotli_decode_checks_limits_and_complete_stream_after_output_blocks) {
    const std::string input(65537, 'b');
    const auto encoded = brotli_compress(input);
    for (const std::size_t cap : {std::size_t{0}, std::size_t{16384}, std::size_t{65536}}) {
        EXPECT_EQ(decode_error(http_content_coding::brotli, encoded, cap), http_content_decode_error::decoded_size_exceeded);
    }
    EXPECT_EQ(decoded(http_content_coding::brotli, encoded, input.size()), input);
    EXPECT_EQ(decode_error(http_content_coding::brotli, std::string_view(encoded).substr(0, encoded.size() - 1), input.size()), http_content_decode_error::invalid_content);

    // A codec step may finish producing the body before the wrapper rejects
    // trailing input. Deliver that body once, then replay the terminal error.
    const auto with_trailing = encoded + "trailing";
    ruvia::http_content_decoder decoder(http_content_coding::brotli, {.max_decoded_bytes_ = input.size()});
    std::vector<char> scratch(input.size());
    const auto step = decoder.decode(with_trailing, scratch);
    const auto* bytes = step.get_if<ruvia::decode_output>();
    ASSERT_NE(bytes, nullptr);
    EXPECT_EQ(bytes->text(), input);
    EXPECT_EQ(step.consumed_bytes(), encoded.size());
    EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
    const auto end = decoder.finish_input();
    const auto* failure = end.get_if<ruvia::http_content_decode_failure>();
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error(), http_content_decode_error::invalid_content);
    EXPECT_EQ(end.consumed_bytes(), 0U);
}

TEST(Ruvia, http_content_decode_accepts_empty_encoded_input_as_empty_content) {
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd}) {
        EXPECT_EQ(decoded(coding, {}, 0), std::string{});
    }

    constexpr std::array codings{http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd};
    ruvia::http_codec_memory exhausted(0);
    const auto stacked = decode_http_content(codings, {}, {.max_decoded_bytes_ = 0, .memory_ = &exhausted});
    ASSERT_TRUE(stacked.has_value());
    EXPECT_TRUE(stacked->empty());
}

TEST(Ruvia, http_content_decode_zero_cap_allows_only_empty_content) {
    const struct {
        http_content_coding coding_;
        std::string encoded_;
    } empty_cases[] = {
        {http_content_coding::gzip, gzip_compress({})},
        {http_content_coding::brotli, brotli_compress({})},
        {http_content_coding::zstd, zstd_compress({})},
    };
    for (const auto& test : empty_cases) {
        auto result_value = decode_http_content(std::array{test.coding_}, test.encoded_, {.max_decoded_bytes_ = 0});
        EXPECT_TRUE(result_value.has_value());
        if (result_value) {
            EXPECT_TRUE(result_value->empty());
        }
    }
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::identity, http_content_coding::brotli};
    const auto empty_member = gzip_compress({});
    const auto stacked = decode_http_content(codings, brotli_compress(empty_member), {.max_decoded_bytes_ = empty_member.size()});
    ASSERT_TRUE(stacked.has_value());
    EXPECT_TRUE(stacked->empty());
    EXPECT_TRUE(decode_error(http_content_coding::gzip, gzip_compress("x"), 0) == http_content_decode_error::decoded_size_exceeded);
}

TEST(Ruvia, zstd_decode_truncated_frame_rejected) {
    const std::string plain(4096, 'z');
    // Dropping the final bytes yields an incomplete frame that must be rejected,
    // matching the zlib/brotli decoders (regression guard for silent-truncation).
    EXPECT_TRUE(!zstd_round_trip(plain, 4).has_value());
}

TEST(Ruvia, response_coding_sets_and_selection_snapshots_distinguish_every_supported_coding) {
    constexpr ruvia::http_content_coding codings[]{ruvia::http_content_coding::identity, ruvia::http_content_coding::gzip, ruvia::http_content_coding::deflate, ruvia::http_content_coding::brotli, ruvia::http_content_coding::zstd};
    for (const auto coding : codings) {
        auto candidates = ruvia::http_response_coding_candidates::empty();
        candidates.include(coding);
        ruvia::http_response_coding_qualities qualities;
        const std::string field = std::string(ruvia::http_content_coding_token(coding)) + ";q=1,*;q=0" + (coding == ruvia::http_content_coding::identity ? "" : ",identity;q=0");
        qualities.update(field);
        const auto selected = ruvia::http_response_coding_selection::from_qualities(qualities, candidates);
        EXPECT_TRUE(selected.acceptable());
        EXPECT_TRUE(selected.coding() == coding);
        for (const auto other : codings) {
            EXPECT_TRUE(candidates.contains(other) == (other == coding));
            EXPECT_TRUE(selected.accepts(other) == (other == coding));
            EXPECT_TRUE(ruvia::http_response_coding_candidates::all().contains(other));
        }
    }
}

namespace {

using ruvia::http_accepted_encoding_quality;
using ruvia::http_content_coding;
using ruvia::http_response_coding_candidates;
using ruvia::http_response_coding_qualities;
using ruvia::http_response_coding_selection;

// Reference form: one full Accept-Encoding scan per coding. The aggregate
// single-pass update must produce identical qualities.
struct reference_qualities final {
    http_accepted_encoding_quality gzip_;
    http_accepted_encoding_quality brotli_;
    http_accepted_encoding_quality zstd_;
    http_accepted_encoding_quality identity_;
};

reference_qualities reference_three_pass(std::string_view header_value) {
    reference_qualities ref;
    ref.gzip_.update(header_value, "gzip");
    ref.brotli_.update(header_value, "br");
    ref.zstd_.update(header_value, "zstd");
    ref.identity_.update(header_value, "identity");
    return ref;
}

bool same_quality(const http_accepted_encoding_quality& a, const http_accepted_encoding_quality& b) {
    return a.explicit_quality_ == b.explicit_quality_ && a.wildcard_quality_ == b.wildcard_quality_;
}

http_response_coding_selection select_field(std::string_view header_value) {
    http_response_coding_qualities qualities;
    qualities.update(header_value);
    return http_response_coding_selection::from_qualities(qualities);
}

}  // namespace

TEST(Ruvia, response_coding_single_pass_matches_per_coding_scans) {
    const std::string_view cases[] = {
        "gzip, br, zstd",
        "gzip;q=0.5, br;q=0.8, zstd;q=0.3",
        "*",
        "*;q=0.1, gzip;q=0.9",
        "br;q=0, *;q=0.5",
        "identity, gzip",
        "  gzip ,  br ",
        "GZIP, Br, ZSTD",  // token match is case-insensitive
        "x-gzip, br",
        "X-GZIP;q=0.8, gzip;q=0.2, *;q=0.1",
        "gzip;q=0.2, x-gzip;q=0.8",
        "",
        "deflate;q=0.2",  // unknown coding: leaves all three untouched
        "gzip;q=0, gzip;q=0.9",
        ", gzip, , br,",  // empty items are skipped
        "gzip;q=1.0, br;q=0.500",
        R"(gzip;note="a,b";q=0, br;q=0.5)",
    };
    for (const auto header : cases) {
        http_response_coding_qualities qualities;
        qualities.update(header);

        const auto ref = reference_three_pass(header);
        EXPECT_TRUE(same_quality(qualities.gzip_, ref.gzip_));
        EXPECT_TRUE(same_quality(qualities.brotli_, ref.brotli_));
        EXPECT_TRUE(same_quality(qualities.zstd_, ref.zstd_));
        EXPECT_TRUE(same_quality(qualities.identity_, ref.identity_));
    }
}

TEST(Ruvia, response_coding_selection_end_to_end) {
    const auto select = [](std::string_view header_value) {
        const auto selected = select_field(header_value);
        if (!selected.acceptable()) {
            throw std::runtime_error("test expected an acceptable response coding");
        }
        return selected.coding();
    };
    // Server tie-break prefers br > zstd > gzip > deflate at equal q.
    EXPECT_TRUE(select("gzip, br, zstd") == http_content_coding::brotli);
    // Explicit q ordering wins over the tie-break.
    EXPECT_TRUE(select("identity;q=0, gzip;q=0.9, br;q=0.1") == http_content_coding::gzip);
    // A coding at q=0 is excluded even under a permissive wildcard.
    EXPECT_TRUE(select("identity;q=0, br;q=0, *;q=0.5") == http_content_coding::zstd);
    // identity is implicitly q=1, so a lower-quality coding must not override it.
    EXPECT_TRUE(select("gzip;q=0.9") == http_content_coding::identity);
    // A positive wildcard does not lower identity's implicit quality, while an
    // explicit identity preference does.
    EXPECT_TRUE(select("*;q=0.5") == http_content_coding::identity);
    EXPECT_TRUE(select("identity;q=0.1, gzip;q=0.5") == http_content_coding::gzip);
    EXPECT_TRUE(select("identity;q=0.1, deflate;q=0.5") == http_content_coding::deflate);
    // Repeating the same coding is equivalent to multiple matching alternatives:
    // the highest qvalue wins, independently of list order.
    EXPECT_TRUE(select("identity;q=0.5, gzip;q=0.9, gzip;q=0.1") == http_content_coding::gzip);
    EXPECT_TRUE(select("identity;q=0.5, gzip;q=0.1, gzip;q=0.9") == http_content_coding::gzip);
    // The same rule applies to repeated wildcard entries for an unlisted coding.
    EXPECT_TRUE(select("identity;q=0, *;q=0.8, *;q=0.1") == http_content_coding::brotli);
    http_response_coding_qualities repeated;
    repeated.update("gzip;q=0.9, gzip;q=0.1, *;q=0.8, *;q=0.2");
    EXPECT_EQ(repeated.gzip_.explicit_quality_, 900);
    EXPECT_EQ(repeated.brotli_.wildcard_quality_, 800);
    http_response_coding_qualities split_lines;
    split_lines.update("gzip;q=0.9, *;q=0.8");
    split_lines.update("gzip;q=0.1, *;q=0.2");
    EXPECT_EQ(split_lines.gzip_.explicit_quality_, 900);
    EXPECT_EQ(split_lines.brotli_.wildcard_quality_, 800);
    // Accept-Encoding allows only an optional weight after a coding. Unknown
    // parameters and whitespace around q's '=' make the item invalid; they must
    // not inherit the default q=1 and outrank identity.
    EXPECT_TRUE(select("identity;q=0.5, gzip;level=9") == http_content_coding::identity);
    EXPECT_TRUE(select("identity;q=0.5, gzip;q =1") == http_content_coding::identity);
    EXPECT_TRUE(select("identity;q=0.5, gzip;q= 1") == http_content_coding::identity);
    // OWS around the weight delimiter itself is explicitly allowed.
    EXPECT_TRUE(select("identity;q=0.5, gzip \t; \tq=0.8") == http_content_coding::gzip);
    // No acceptable coding is an explicit protocol outcome, not identity.
    for (const auto header : {std::string_view{"identity;q=0"}, std::string_view{"*;q=0"}}) {
        const auto result_value = select_field(header);
        EXPECT_TRUE(!result_value.acceptable());
        EXPECT_TRUE(!result_value.identity_accepted());
    }
    const auto explicit_empty = select_field("");
    EXPECT_TRUE(explicit_empty.acceptable());
    EXPECT_TRUE(explicit_empty.coding() == http_content_coding::identity);
    EXPECT_TRUE(explicit_empty.identity_accepted());
    EXPECT_TRUE(explicit_empty.accepts(http_content_coding::identity));
    EXPECT_TRUE(!explicit_empty.accepts(http_content_coding::gzip));

    const auto no_header = http_response_coding_selection::from_qualities(http_response_coding_qualities{});
    EXPECT_TRUE(no_header.acceptable());
    EXPECT_TRUE(no_header.coding() == http_content_coding::identity);
    EXPECT_TRUE(no_header.identity_accepted());
    EXPECT_TRUE(no_header.accepts(http_content_coding::identity));
    EXPECT_TRUE(no_header.accepts(http_content_coding::gzip));

    auto gzip_only = http_response_coding_candidates::empty();
    gzip_only.include(http_content_coding::gzip);
    const auto absent_header_gzip = http_response_coding_selection::from_qualities(http_response_coding_qualities{}, gzip_only);
    EXPECT_TRUE(absent_header_gzip.acceptable());
    EXPECT_TRUE(absent_header_gzip.coding() == http_content_coding::gzip);
    EXPECT_TRUE(absent_header_gzip.accepts(http_content_coding::gzip));

    http_response_coding_qualities empty_header;
    empty_header.update("");
    // An explicitly empty Accept-Encoding allows only an uncoded representation,
    // so a response policy with only gzip has no acceptable candidate.
    const auto explicit_empty_gzip = http_response_coding_selection::from_qualities(empty_header, gzip_only);
    EXPECT_TRUE(!explicit_empty_gzip.acceptable());
}

TEST(Ruvia, accepted_encoding_quality_treats_gzip_aliases_as_the_same_coding) {
    for (const auto coding : {std::string_view{"gzip"}, std::string_view{"x-gzip"}, std::string_view{"X-GZIP"}}) {
        EXPECT_TRUE(ruvia::http_accepts_encoding("x-gzip", coding));
        EXPECT_TRUE(ruvia::http_accepts_encoding("GZIP", coding));
        EXPECT_TRUE(!ruvia::http_accepts_encoding("x-gzip;q=0, *;q=1", coding));
        EXPECT_TRUE(!ruvia::http_accepts_encoding("gzip;q=0, *;q=1", coding));
        EXPECT_TRUE(ruvia::http_accepts_encoding("x-gzip;q=0.8, *;q=0", coding));
    }
}

TEST(Ruvia, response_coding_gzip_aliases_share_weights_across_field_lines) {
    for (const bool alias_first : {false, true}) {
        const auto first = alias_first ? "x-gzip;q=0.8" : "gzip;q=0.2";
        const auto second = alias_first ? "gzip;q=0.2" : "X-GZIP;q=0.8";
        http_response_coding_qualities qualities;
        qualities.update(first);
        qualities.update(second);
        EXPECT_EQ(qualities.gzip_.explicit_quality_, 800);
        for (const auto coding : {std::string_view{"gzip"}, std::string_view{"x-gzip"}}) {
            http_accepted_encoding_quality quality;
            quality.update(first, coding);
            quality.update(second, coding);
            EXPECT_EQ(quality.explicit_quality_, qualities.gzip_.explicit_quality_);
        }
    }
}

TEST(Ruvia, response_coding_selection_uses_only_available_representations) {
    http_response_coding_qualities qualities;
    qualities.update("br, gzip, identity;q=0");

    auto gzip_only = http_response_coding_candidates::identity_only();
    gzip_only.include(http_content_coding::gzip);
    const auto gzip_selection = http_response_coding_selection::from_qualities(qualities, gzip_only);
    EXPECT_TRUE(gzip_selection.acceptable());
    EXPECT_TRUE(gzip_selection.coding() == http_content_coding::gzip);

    auto identity_only = http_response_coding_candidates::identity_only();
    const auto identity_selection = http_response_coding_selection::from_qualities(qualities, identity_only);
    EXPECT_TRUE(!identity_selection.acceptable());

    // A failed ranking keeps the client's snapshot: the same selection still
    // answers for codings it accepts and ranks another representation set.
    auto brotli_only = http_response_coding_candidates::empty();
    brotli_only.include(http_content_coding::brotli);
    EXPECT_TRUE(identity_selection.accepts(http_content_coding::brotli));
    const auto brotli_selection = identity_selection.select(brotli_only);
    EXPECT_TRUE(brotli_selection.acceptable());
    EXPECT_TRUE(brotli_selection.coding() == http_content_coding::brotli);
}

TEST(RuviaHttpPublicApi, weighted_response_coding_publishes_the_selected_representation_metadata) {
    const auto parsed_request = parse_http1_request_message(
        "GET /notes HTTP/1.1\r\nHost: example.test\r\n"
        "Accept-Encoding: gzip;q=0.73, br;q=0.9\r\n"
        "accept-encoding: zstd;q=0.729, identity;q=0.2, DeFlAtE;q=0.731\r\n\r\n");
    ASSERT_TRUE(parsed_request.complete());
    const auto& request = parsed_request.state_.request();

    // Brotli is unavailable; deflate beats the available gzip by one thousandth.
    auto candidates = http_response_coding_candidates::identity_only();
    candidates.include(http_content_coding::gzip).include(http_content_coding::zstd).include(http_content_coding::deflate);
    const auto selected = ruvia::http_response_coding_selection_for(request).select(candidates);
    ASSERT_TRUE(selected.acceptable());
    ASSERT_EQ(selected.coding(), http_content_coding::deflate);

    constexpr std::string_view plain = "Release notes for today.\nRelease notes for today.\nRelease notes for today.\n";
    auto coded = encode_http_content(selected.coding(), plain, {.max_encoded_bytes_ = 256});
    ASSERT_TRUE(coded.has_value());
    const auto coded_length = coded->size();
    ASSERT_NE(coded_length, plain.size());
    ruvia::http_response response;
    response.header("Content-Type", "text/plain; charset=utf-8");
    response.header("Content-Length", std::to_string(plain.size()));
    response.header("ETag", R"("notes-v1")");
    response.header("Accept-Ranges", "bytes");
    response.body(plain);
    response.replace_body_with_content_encoding(std::move(*coded), ruvia::http_content_coding_token(selected.coding()));

    const auto write_plan = ruvia::plan_buffered_http_response_write(request.known_method(), response);
    const auto head_plan = ruvia::plan_http1_buffered_response_head(write_plan, parsed_request.state_.connection_plan());
    ruvia::http_response_head_buffer head_wire;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, head_wire, head_plan).has_value());
    ASSERT_TRUE(head_plan.send_body());
    std::string wire(head_wire.view());
    wire.append(response.body());
    const auto received = parse_wire("GET", wire);
    const auto* parsed = received.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);
    const auto& head = parsed->head();
    EXPECT_EQ(head.header("Content-Encoding"), "deflate");
    EXPECT_EQ(head.content_length(), coded_length);
    EXPECT_EQ(head.header("Content-Type"), "text/plain; charset=utf-8");
    EXPECT_EQ(head.header("ETag"), R"(W/"notes-v1")");
    EXPECT_FALSE(head.header("Accept-Ranges").has_value());
    EXPECT_EQ(decoded(http_content_coding::deflate, std::string_view(wire).substr(received.consumed_bytes()), plain.size()), plain);
}

TEST(Ruvia, response_coding_variants_publish_consistent_validators_and_vary) {
    constexpr std::string_view plain = "Hello World!\nHello World!\nHello World!\nHello World!\nHello World!\n";
    const auto gzip = gzip_compress(plain);
    ASSERT_FALSE(gzip.empty());
    constexpr auto append = ruvia::http_response_header_mode::append;
    constexpr struct {
        std::string_view etag_;
        std::string_view gzip_etag_;
        std::string_view first_vary_;
        std::string_view second_vary_;
        std::string_view expected_vary_;
        bool wildcard_;
    } cases[] = {
        {R"("Page,42")", R"(W/"Page,42")", "Accept-Language, Origin", "User-Agent", "Accept-Language, Origin, User-Agent, Accept-Encoding", false},
        {R"(W/"Page,42")", R"(W/"Page,42")", "Accept-Language", "aCcEpT-eNcOdInG, Origin", "Accept-Language, Accept-Encoding, Origin", false},
        {R"("Page,42")", R"(W/"Page,42")", "*", {}, "*", true},
        {R"(W/"Page,42")", R"(W/"Page,42")", "Accept-Language", "Origin, *", "*", true},
    };
    constexpr std::array identity_request{ruvia::http_header_view{"Accept-Encoding", "identity"}};
    constexpr std::array gzip_request{ruvia::http_header_view{"Accept-Encoding", "gzip"}};
    for (const auto& test : cases) {
        SCOPED_TRACE(test.expected_vary_);
        for (const auto& request : {identity_request, gzip_request}) {
            const auto preference = request.front().value();
            SCOPED_TRACE(preference);
            const auto selection = select_field(preference);
            ASSERT_TRUE(selection.acceptable());
            const bool coded = selection.coding() == http_content_coding::gzip;

            ruvia::http_response response;
            response.header("Content-Type", "text/plain");
            response.header("ETag", test.etag_);
            response.header("Vary", test.first_vary_);
            if (!test.second_vary_.empty()) {
                response.header("vary", test.second_vary_, append);
            }
            response.body(plain);
            response.add_vary_token("Accept-Encoding");
            if (coded) {
                response.replace_body_with_content_encoding(std::string(gzip), ruvia::http_content_coding_token(selection.coding()));
            }

            const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
            const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11);
            ruvia::http_response_head_buffer wire;
            ASSERT_TRUE(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, connection)).has_value());
            const auto received = parse_wire("GET", wire.view(), http1_close_policy::allow_reuse, request);
            const auto* parsed = received.get_if<ruvia::http1_parsed_client_response_head>();
            ASSERT_NE(parsed, nullptr);
            const auto& head = parsed->head();

            // RFC 9110 §8.8.3.3: coded bytes cannot share the original strong validator.
            const bool expect_gzip = preference == "gzip";
            const auto expected_body = expect_gzip ? std::string_view(gzip) : plain;
            EXPECT_EQ(response.body(), expected_body);
            EXPECT_EQ(head.content_length(), expected_body.size());
            EXPECT_EQ(head.header("Content-Encoding"), expect_gzip ? std::optional<std::string_view>{"gzip"} : std::nullopt);
            const auto etag = head.unique_header("ETag");
            ASSERT_EQ(etag.status_, ruvia::unique_lookup_status::found);
            EXPECT_EQ(etag.value_, expect_gzip ? test.gzip_etag_ : test.etag_);

            // RFC 9110 §5.3: folding field lines preserves their member order.
            std::string vary_value;
            for (const auto& field : head.headers()) {
                if (ruvia::http_ascii_equals_ignore_case(field.name(), "Vary")) {
                    if (!vary_value.empty()) {
                        vary_value.append(", ");
                    }
                    vary_value.append(field.value());
                }
            }
            EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case(vary_value, test.expected_vary_)) << vary_value;

            // RFC 9111 §4.1: a wildcard cannot match even the original request.
            const auto vary = ruvia::parse_http_vary(head.headers());
            EXPECT_EQ(ruvia::http_vary_requests_match(vary, request, request), !test.wildcard_);
            EXPECT_FALSE(ruvia::http_vary_requests_match(vary, identity_request, gzip_request));
        }
    }
}

TEST(Ruvia, http_accepts_encoding_rfc9110_identity_rules) {
    using ruvia::http_accepts_encoding;

    // RFC 9110 §12.5.3: Empty field-value accepts only identity.
    EXPECT_TRUE(http_accepts_encoding("", "identity"));
    EXPECT_TRUE(!http_accepts_encoding("", "gzip"));

    // RFC 9110 §12.5.3: "identity" is always acceptable unless specifically refused.
    EXPECT_TRUE(http_accepts_encoding("gzip", "identity"));
    EXPECT_TRUE(http_accepts_encoding("gzip, br", "identity"));
    EXPECT_TRUE(http_accepts_encoding("*;q=0.5", "identity"));

    // Explicitly refused with identity;q=0.
    EXPECT_TRUE(!http_accepts_encoding("identity;q=0", "identity"));
    EXPECT_TRUE(!http_accepts_encoding("gzip, identity;q=0", "identity"));

    // Refused by wildcard *;q=0 when identity is not specifically included.
    EXPECT_TRUE(!http_accepts_encoding("*;q=0", "identity"));
    EXPECT_TRUE(!http_accepts_encoding("gzip, *;q=0", "identity"));

    // Explicit identity;q>0 overrides *;q=0.
    EXPECT_TRUE(http_accepts_encoding("gzip, *;q=0, identity;q=0.5", "identity"));

    // Explicit identity;q>0.
    EXPECT_TRUE(http_accepts_encoding("identity;q=0.1", "identity"));

    // http_accepted_encoding_quality accepts(bool) overload check.
    http_accepted_encoding_quality quality;
    quality.update("gzip", "identity");
    EXPECT_TRUE(quality.accepts(true));
    EXPECT_TRUE(!quality.accepts(false));
}

TEST(Ruvia, accepted_encoding_weights_do_not_allow_media_parameter_slots) {
    for (const std::string_view item : {"gzip;", "gzip;;q=1", "gzip;q=1;", "gzip; ;q=1;"}) {
        EXPECT_TRUE(!ruvia::http_accepts_encoding(item, "gzip"));
        http_response_coding_qualities qualities;
        qualities.update("identity;q=0.5");
        qualities.update(item);
        const auto selected = http_response_coding_selection::from_qualities(qualities);
        EXPECT_TRUE(selected.acceptable());
        EXPECT_TRUE(selected.coding() == http_content_coding::identity);
        EXPECT_TRUE(!selected.accepts(http_content_coding::gzip));
    }
    EXPECT_TRUE(!ruvia::http_accepts_encoding("*;;q=1", "extension"));
    EXPECT_TRUE(!ruvia::http_accepts_encoding("extension;q=0.8;", "extension"));
    EXPECT_TRUE(ruvia::http_accepts_encoding("extension;q=0.8", "extension"));
}

TEST(RuviaHttpPublicApi, public_quality_and_media_range_parsers_preserve_wildcards) {
    EXPECT_EQ(ruvia::parse_http_quality_value("0"), 0);
    EXPECT_EQ(ruvia::parse_http_quality_value("0."), 0);
    EXPECT_EQ(ruvia::parse_http_quality_value("0.125"), 125);
    EXPECT_EQ(ruvia::parse_http_quality_value("1.000"), 1000);
    for (const auto invalid : {" 0.5", "0.5 ", ".5", "1.001", "0.1234", "-1", "\"0.5\""}) {
        EXPECT_FALSE(ruvia::parse_http_quality_value(invalid).has_value()) << invalid;
    }
    const auto wildcard = ruvia::parse_http_media_range("*/*;q=0.25");
    ASSERT_TRUE(wildcard.has_value());
    EXPECT_EQ(wildcard->type_, "*");
    EXPECT_EQ(wildcard->subtype_, "*");
    EXPECT_EQ(wildcard->quality_, 250);
    const auto type = ruvia::parse_http_media_range("Text/*;charset=utf-8;q=0");
    ASSERT_TRUE(type.has_value());
    EXPECT_EQ(type->type_, "Text");
    EXPECT_EQ(type->subtype_, "*");
    EXPECT_EQ(type->quality_, 0);
    EXPECT_EQ(type->parameter_count_, 1U);
    EXPECT_FALSE(ruvia::parse_http_media_range("*/json"));
    EXPECT_FALSE(ruvia::parse_http_media_range("text/*;q=bad"));
    EXPECT_FALSE(ruvia::parse_http_media_range("text/*;q=0.5;q=1"));
}

TEST(Ruvia, response_custom_coding_distinguishes_missing_and_empty_preferences) {
    const auto missing = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    const auto empty = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nAccept-Encoding:\r\n\r\n");
    ASSERT_TRUE(missing.complete());
    ASSERT_TRUE(empty.complete());
    EXPECT_TRUE(ruvia::http_accepts_encoding(missing.state_.request(), "custom"));
    EXPECT_FALSE(ruvia::http_accepts_encoding(empty.state_.request(), "custom"));
    EXPECT_TRUE(ruvia::http_accepts_encoding(empty.state_.request(), "identity"));
    ruvia::http_response response;
    response.header("Content-Encoding", "custom");
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(ruvia::http_response_coding_selection_for(missing.state_.request()), response, &missing.state_.request()), ruvia::http_response_content_coding_status::accepted);
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(ruvia::http_response_coding_selection_for(empty.state_.request()), response, &empty.state_.request()), ruvia::http_response_content_coding_status::not_acceptable);
}

TEST(Ruvia, response_custom_coding_explicit_quality_overrides_wildcard_across_lines) {
    const auto parsed = ruvia::test::parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Accept-Encoding: *;q=0.8, custom;q=0, gzip\r\n"
        "Accept-Encoding: CUSTOM;q=0.4, unrelated;note=\"a, compress;q=1, tail\", x-compress;q=0, *;q=0\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto selection = ruvia::http_response_coding_selection_for(parsed.state_.request());
    EXPECT_TRUE(selection.accepts("CuStOm", parsed.state_.request()));
    EXPECT_TRUE(selection.accepts("another", parsed.state_.request()));
    EXPECT_FALSE(selection.accepts("compress", parsed.state_.request()));
    ruvia::http_response response;
    response.header("Content-Encoding", "gzip, CUSTOM, another");
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::accepted);
    response.header("Content-Encoding", "compress, X-COMPRESS", ruvia::http_response_header_mode::append);
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::not_acceptable);
}

TEST(Ruvia, mixed_content_encoding_preserves_application_order_and_negotiates_every_coding) {
    // HEAD exposes the coding stack of an application-supplied representation
    // without requiring Ruvia to implement either exi or the private coding.
    ruvia::http_response response;
    response.header("Content-Encoding", "exi, Example+Delta");
    response.header("Content-Type", "application/xml");
    response.header("content-encoding", "gzip", ruvia::http_response_header_mode::append);

    using status = ruvia::http_response_content_coding_status;
    const std::pair<std::string_view, status> cases[] = {
        {"Accept-Encoding: gzip, exi\r\n"
         "accept-encoding: *;q=0.250\r\n",
            status::accepted},
        {"Accept-Encoding: *;q=0.25, exi, example+delta\r\n"
         "accept-encoding: GZIP;q=0.\r\n",
            status::not_acceptable},
        {"Accept-Encoding: gzip, exi, *;q=0.25\r\n"
         "accept-encoding: EXAMPLE+DELTA;q=0.000\r\n",
            status::not_acceptable},
        {"Accept-Encoding: *;q=0., Example+Delta \t; \tQ=0.001\r\n"
         "accept-encoding: gzip;Q=1., EXI\r\n",
            status::accepted},
        {"Accept-Encoding: *;q=0., gzip\r\n"
         "accept-encoding: EXI\r\n",
            status::not_acceptable},
    };
    for (const auto& [fields, expected] : cases) {
        SCOPED_TRACE(fields);
        const auto wire = std::string("HEAD / HTTP/1.1\r\nHost: example.test\r\n").append(fields).append("\r\n");
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        const auto& request = parsed.state_.request();
        EXPECT_EQ(ruvia::evaluate_http_response_content_coding(ruvia::http_response_coding_selection_for(request), response, &request), expected);
    }

    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11);
    ruvia::http_response_head_buffer head;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, head, ruvia::plan_http1_buffered_response_head(write_plan, connection)).has_value());
    const auto received = parse_wire("HEAD", head.view());
    const auto* parsed = received.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);

    constexpr std::array<std::string_view, 3> expected{"exi", "example+delta", "gzip"};
    std::size_t index = 0;
    for (const auto& field : parsed->head().headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Content-Encoding")) {
            ruvia::http_visit_comma_separated_quoted_field_items(field.value(), [&](std::string_view coding) {
                if (index < expected.size()) {
                    EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case(coding, expected[index])) << "coding " << index << ": " << coding;
                }
                ++index;
                return true;
            });
        }
    }
    EXPECT_EQ(index, expected.size());
    const auto decode_plan = ruvia::parse_http_content_coding_headers(parsed->head().headers());
    EXPECT_NE(decode_plan.unsupported(), nullptr);
    EXPECT_EQ(decode_plan.invalid(), nullptr);
}

TEST(Ruvia, response_coding_stack_checks_every_known_and_custom_member_without_common_case_allocation) {
    const auto parsed = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip, custom, other, br;q=0\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto selection = ruvia::http_response_coding_selection_for(parsed.state_.request());
    ruvia::http_response response;
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::absent);
    response.header("Content-Encoding", "gzip, CUSTOM, other, custom");
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::accepted);
    response.header("Content-Encoding", "br", ruvia::http_response_header_mode::append);
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::not_acceptable);
    EXPECT_THROW(response.header("Content-Encoding", "gzip;param=value"), std::invalid_argument);
}

TEST(Ruvia, response_coding_extension_stack_is_not_limited_by_decoder_depth) {
    const auto parsed = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nAccept-Encoding: *, ninth;q=0\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto selection = ruvia::http_response_coding_selection_for(parsed.state_.request());
    ruvia::http_response response;
    response.header("Content-Encoding", "first, second, third, fourth, fifth, sixth, seventh, eighth, ninth");
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::not_acceptable);
    response.header("Content-Encoding", "first, second, third, fourth, fifth, sixth, seventh, eighth, tenth");
    EXPECT_EQ(ruvia::evaluate_http_response_content_coding(selection, response, &parsed.state_.request()), ruvia::http_response_content_coding_status::accepted);
}

using ruvia::decode_http_content;
using ruvia::encode_http_content;
using ruvia::http_content_coding;

namespace {

constexpr std::array compressing_codings{http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd};

// Compressible but not trivially repetitive, so encoders emit several output
// blocks for the larger sizes.
[[nodiscard]] std::string sample_body(std::size_t size, unsigned seed) {
    std::string body(size, '\0');
    unsigned state_value = seed * 2654435761U + 1U;
    for (std::size_t i = 0; i < size; ++i) {
        state_value = state_value * 1103515245U + 12345U;
        body[i] = static_cast<char>('a' + ((state_value >> 16U) % 7U) + ((i / 64U) % 3U));
    }
    return body;
}

[[nodiscard]] std::string one_shot(http_content_coding coding, std::string_view input, std::size_t cap) {
    auto result_value = encode_http_content(coding, input, {.max_encoded_bytes_ = cap});
    return result_value.has_value() ? std::move(*result_value) : std::string();
}

}  // namespace

TEST(Ruvia, pooled_encoder_encode_matches_one_shot_bytes) {
    constexpr std::array sizes{std::size_t{0}, std::size_t{1}, std::size_t{1000}, std::size_t{8192}, std::size_t{70'000}, std::size_t{300'000}};
    ruvia::http_content_codecs codecs;
    for (const auto coding : compressing_codings) {
        unsigned seed = 0;
        // Twice through, so every size also follows a larger representation.
        for (int round = 0; round < 2; ++round) {
            for (const auto size : sizes) {
                const auto input = sample_body(size, ++seed);
                const auto expected = one_shot(coding, input, input.size() + 1024);
                {
                    // A capped encode leaves the stream consumed; releasing the
                    // lease resets it for the next representation.
                    auto capped = codecs.acquire_encoder(coding);
                    const auto capped_result = capped.encoder().encode(input, {.max_encoded_bytes_ = expected.size() - 1});
                    ASSERT_FALSE(capped_result.has_value());
                    EXPECT_EQ(capped_result.error(), ruvia::http_content_encode_error::encoded_size_exceeded);
                }
                auto lease = codecs.acquire_encoder(coding);
                EXPECT_TRUE(lease.encoder().coding() == coding);
                const auto actual = lease.encoder().encode(input, {.max_encoded_bytes_ = input.size() + 1024});
                EXPECT_TRUE(actual.has_value());
                EXPECT_TRUE(actual.value_or(std::string()) == expected);
                const auto decoded = decode_http_content(std::array{coding}, actual.value_or(std::string()), {.max_decoded_bytes_ = size});
                EXPECT_TRUE(decoded.has_value());
                if (decoded) {
                    EXPECT_TRUE(std::string_view(*decoded) == input);
                }
            }
        }
    }
}

TEST(RuviaHttpPublicApi, encoder_pool_discards_failed_encoder_after_exception_is_caught) {
    codec_allocation_probe probe;
    ruvia::http_codec_memory memory(32 * 1024 * 1024, probe.callbacks());
    ruvia::http_content_codecs codecs({.memory_ = &memory});
    constexpr auto coding = http_content_coding::zstd;
    constexpr std::string_view input = "pooled representation";
    {
        auto lease = codecs.acquire_encoder(coding);
        probe.fail_after_ = probe.allocations_;
        ASSERT_THROW((void)lease.encoder().encode(input, {.max_encoded_bytes_ = 1024}), codec_test_allocation_error);
        EXPECT_EQ(lease.encoder().state(), ruvia::codec_state::failed);
    }
    EXPECT_EQ(memory.live_bytes(), 0U);
    EXPECT_EQ(probe.live_bytes_, 0U);

    probe.fail_after_ = (std::numeric_limits<std::size_t>::max)();
    auto lease = codecs.acquire_encoder(coding);
    const auto encoded = lease.encoder().encode(input, {.max_encoded_bytes_ = 1024});
    ASSERT_TRUE(encoded.has_value());
    EXPECT_EQ(decoded(coding, *encoded, input.size()), input);
}

TEST(RuviaHttpPublicApi, encoder_pool_destroys_streaming_encoder_and_recycles_fresh_or_finished) {
    for (const auto coding : compressing_codings) {
        codec_allocation_probe probe;
        ruvia::http_codec_memory memory(64 * 1024 * 1024, probe.callbacks());
        ruvia::http_content_codecs codecs({.memory_ = &memory});

        const bool pooled = coding != http_content_coding::brotli;
        // Untouched fresh lease recycles back into the pool for resettable native codecs.
        {
            auto fresh = codecs.acquire_encoder(coding);
            EXPECT_GT(memory.live_bytes(), 0U);
        }
        if (pooled) {
            EXPECT_GT(memory.live_bytes(), 0U);
        } else {
            EXPECT_EQ(memory.live_bytes(), 0U);
        }

        // Mid-flight streaming lease destroyed without finish() (e.g. coroutine
        // cancellation) must be destroyed instead of returned to the pool.
        {
            auto streaming = codecs.acquire_encoder(coding);
            std::string partial;
            streaming.encoder().write("partial-chunk", partial);
            EXPECT_EQ(streaming.encoder().state(), ruvia::codec_state::active);
        }
        EXPECT_EQ(memory.live_bytes(), 0U);
        EXPECT_EQ(probe.live_bytes_, 0U);

        // Explicit recycle() on a streaming encoder also refuses pooling.
        {
            auto streaming = codecs.acquire_encoder(coding);
            std::string partial;
            streaming.encoder().write("partial-chunk", partial);
            streaming.recycle();
        }
        EXPECT_EQ(memory.live_bytes(), 0U);
        EXPECT_EQ(probe.live_bytes_, 0U);

        // Cleanly finished encoder recycles via explicit recycle() for resettable native codecs.
        {
            auto finished = codecs.acquire_encoder(coding);
            std::string output;
            finished.encoder().write("complete-chunk", output);
            finished.encoder().finish(output);
            EXPECT_EQ(finished.encoder().state(), ruvia::codec_state::finished);
            finished.recycle();
            if (pooled) {
                EXPECT_GT(memory.live_bytes(), 0U);
            } else {
                EXPECT_EQ(memory.live_bytes(), 0U);
            }
        }
        if (pooled) {
            EXPECT_GT(memory.live_bytes(), 0U);
        } else {
            EXPECT_EQ(memory.live_bytes(), 0U);
        }
    }
}

TEST(RuviaHttpPublicApi, brotli_encoder_reserves_working_set_before_state_init) {
    std::size_t working_set = 0;
    {
        ruvia::http_codec_memory measuring;
        http_content_encoder encoder(http_content_coding::brotli, {.memory_ = &measuring});
        working_set = measuring.live_bytes();
    }
    ASSERT_GT(working_set, 0U);

    ruvia::http_codec_memory tight(working_set - 1);
    EXPECT_THROW((void)http_content_encoder(http_content_coding::brotli, {.memory_ = &tight}), std::bad_alloc);
    EXPECT_EQ(tight.live_bytes(), 0U);
    EXPECT_THROW((void)http_content_encoder(http_content_coding::brotli, {.max_memory_bytes_ = working_set - 1}), std::bad_alloc);

    ruvia::http_codec_memory exact(working_set);
    {
        http_content_encoder brotli(http_content_coding::brotli, {.memory_ = &exact});
        EXPECT_EQ(exact.live_bytes(), working_set);
        EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.memory_ = &exact}), std::bad_alloc);

        const std::string payload = sample_body(128 * 1024, 7);
        std::string output;
        brotli.write(payload, output);
        brotli.finish(output);
        EXPECT_EQ(decoded(http_content_coding::brotli, output, payload.size()), payload);
    }
    EXPECT_EQ(exact.live_bytes(), 0U);
}

TEST(RuviaHttpPublicApi, brotli_high_quality_encoder_fits_bounded_budget_and_releases_memory) {
    constexpr std::size_t budget_bytes = 32U * 1024U * 1024U;
    for (const int quality : {10, 11}) {
        SCOPED_TRACE(quality);
        std::size_t working_set = 0;
        {
            ruvia::http_codec_memory measuring;
            http_content_encoder encoder(http_content_coding::brotli, {.memory_ = &measuring, .compression_level_ = quality});
            working_set = measuring.live_bytes();
        }
        ASSERT_GT(working_set, 0U);
        EXPECT_LT(working_set, budget_bytes);

        ruvia::http_codec_memory tight(working_set - 1);
        EXPECT_THROW((void)http_content_encoder(http_content_coding::brotli, {.memory_ = &tight, .compression_level_ = quality}), std::bad_alloc);
        EXPECT_EQ(tight.live_bytes(), 0U);

        const std::string payload = sample_body(32 * 1024, 11U + static_cast<unsigned>(quality));
        for (const std::size_t limit : {budget_bytes, working_set}) {
            codec_allocation_probe probe;
            ruvia::http_codec_memory memory(limit, probe.callbacks());
            {
                http_content_encoder encoder(http_content_coding::brotli, {.memory_ = &memory, .compression_level_ = quality});
                EXPECT_EQ(memory.live_bytes(), working_set);
                std::string output;
                encoder.write(payload, output);
                encoder.finish(output);
                EXPECT_EQ(decoded(http_content_coding::brotli, output, payload.size()), payload);
            }
            EXPECT_EQ(memory.live_bytes(), 0U);
            EXPECT_EQ(probe.live_bytes_, 0U);
        }
    }
}

namespace {

void check_encoder_alias(ruvia::http_content_coding coding) {
    std::string input(8 * 1024 * 1024 + 37, '\0');
    std::uint64_t random = 0x2b19ab247313fc6dULL;
    for (auto& byte : input) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        byte = static_cast<char>(random);
    }

    for (const std::size_t input_offset : {std::size_t{0}, std::size_t{23}}) {
        {
            std::string output(input_offset, 'p');
            output.append(input);
            const auto padding_offset = output.size();
            output.resize(output.capacity(), '#');
            const auto prefix_size = output.size();
            {
                ruvia::http_content_encoder encoder(coding);
                encoder.write(std::string_view(output).substr(input_offset, input.size()), output, true);
                encoder.finish(output);
            }
            EXPECT_EQ(std::string_view(output).substr(0, input_offset), std::string(input_offset, 'p'));
            EXPECT_EQ(std::string_view(output).substr(input_offset, input.size()), std::string_view(input));
            EXPECT_EQ(std::string_view(output).substr(padding_offset, prefix_size - padding_offset), std::string(prefix_size - padding_offset, '#'));

            const auto decoded = ruvia::decode_http_content(std::array{coding}, std::string_view(output).substr(prefix_size), {.max_decoded_bytes_ = input.size()});
            EXPECT_TRUE(decoded.has_value());
            if (decoded) {
                EXPECT_EQ(std::string_view(*decoded), std::string_view(input));
            }
        }
    }
}

}  // namespace

TEST(Ruvia, http_content_encoder_accepts_input_borrowed_from_output) {
    for (const auto coding : {ruvia::http_content_coding::identity, ruvia::http_content_coding::gzip, ruvia::http_content_coding::deflate, ruvia::http_content_coding::brotli, ruvia::http_content_coding::zstd}) {
        SCOPED_TRACE(ruvia::http_content_coding_token(coding));
        check_encoder_alias(coding);
    }
}

TEST(Ruvia, http_content_encoder_identity_preserves_aliased_terminator) {
    constexpr std::string_view prefix = "prefix: ";
    for (const bool reserve_spare : {false, true}) {
        SCOPED_TRACE(reserve_spare);
        std::string output = std::string(prefix) + "payload";
        if (reserve_spare) {
            output.reserve(2 * output.size() + 1);
        } else {
            output.resize(output.capacity(), '#');
        }
        const std::string_view suffix(output.data() + prefix.size(), output.size() - prefix.size() + 1);
        auto expected = output + output.substr(prefix.size());
        expected.push_back('\0');
        http_content_encoder encoder(http_content_coding::identity);
        encoder.write(suffix, output);
        encoder.finish(output);
        EXPECT_EQ(output, expected);
    }
}

TEST(Ruvia, content_encoding_field_lines_fold_in_order_ignoring_other_fields) {
    const std::array unrelated{ruvia::http_header("Content-Type", "text/plain")};
    const auto missing = ruvia::parse_http_content_coding_headers(unrelated);
    EXPECT_TRUE(missing.codings().empty());
    EXPECT_TRUE(missing.invalid() == nullptr);
    EXPECT_TRUE(missing.unsupported() == nullptr);

    const std::array lines{ruvia::http_header("Content-Encoding", "gzip"), ruvia::http_header("Content-Type", "text/plain"), ruvia::http_header("content-encoding", "deflate"), ruvia::http_header("Content-Encoding", "br")};
    const auto stacked = ruvia::parse_http_content_coding_headers(lines);
    constexpr std::array expected{ruvia::http_content_coding::gzip, ruvia::http_content_coding::deflate, ruvia::http_content_coding::brotli};
    EXPECT_TRUE(stacked.invalid() == nullptr);
    EXPECT_TRUE(stacked.unsupported() == nullptr);
    EXPECT_EQ(stacked.codings().size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_TRUE(stacked.codings()[i] == expected[i]);
    }
}

TEST(RuviaHttpPublicApi, buffered_content_validates_outer_members_after_inner_stream_end) {
    constexpr std::array codings{http_content_coding::deflate, http_content_coding::gzip};
    const auto first = gzip_compress(zlib_deflate_compress("done"));
    const auto empty = gzip_compress("");
    const auto valid = decode_http_content(codings, first + empty);
    ASSERT_TRUE(valid);
    EXPECT_EQ(*valid, "done");

    // No inner frame, bytes after its end, or a truncated outer trailer.
    for (const auto& wire : {empty, first + gzip_compress("!"), first + empty.substr(0, empty.size() - 1)}) {
        const auto invalid = decode_http_content(codings, wire);
        ASSERT_FALSE(invalid);
        EXPECT_EQ(invalid.error(), http_content_decode_error::invalid_content);
    }
}

TEST(RuviaHttpPublicApi, content_decoding_reverses_brotli_and_zstd_under_fragmented_consumption) {
    const std::string plain = std::string(1024, 'x') + " stacked content";
    const auto inner_wire = brotli_compress(plain);
    ASSERT_GT(inner_wire.size(), 1U);
    const auto inner = std::string_view(inner_wire);
    const auto first = zstd_compress(inner.substr(0, inner.size() / 2));
    const auto second = zstd_compress(inner.substr(inner.size() / 2));
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(second.empty());
    const auto wire = first + second;

    const auto field = parse_http_content_coding("br, zstd");
    ASSERT_EQ(field.codings().size(), 2U);
    const auto options = ruvia::http_content_decode_options{.max_decoded_bytes_ = plain.size()};
    const auto buffered = decode_http_content(field.codings(), wire, options);
    ASSERT_TRUE(buffered.has_value());
    EXPECT_EQ(*buffered, plain);

    ruvia::http_content_decoder outer(field.codings().back(), options);
    ruvia::http_content_decoder inner_decoder(field.codings().front(), options);
    std::string output;
    std::string intermediate;
    for (const char& byte : wire) {
        intermediate.clear();
        ASSERT_FALSE(append_content_decoded(outer, std::string_view(&byte, 1), intermediate, 1).has_value());
        for (const char& decoded_byte : intermediate) {
            ASSERT_FALSE(append_content_decoded(inner_decoder, std::string_view(&decoded_byte, 1), output, 1).has_value());
        }
    }
    EXPECT_TRUE(outer.finish_input().holds<ruvia::decode_complete>());
    EXPECT_TRUE(inner_decoder.finish_input().holds<ruvia::decode_complete>());
    EXPECT_EQ(output, plain);
}

namespace {
using ruvia::decode_url_component;
using ruvia::has_url_encoding;
using mode_type = ruvia::url_decode_mode;

std::optional<std::string> url_decode(std::string_view in, ruvia::url_decode_mode mode) {
    std::string storage;
    const auto decoded = ruvia::decode_url_component(in, storage, mode);
    if (!decoded.has_value()) {
        return std::nullopt;
    }
    return std::string(*decoded);
}

}  // namespace

// Percent-encoding: decoding a component or a form field, validating one, and walking encoded
// pairs.

TEST(Ruvia, url_decode_rejects_shifted_output_before_writing_at_compile_time_and_runtime) {
    const auto decode = [](std::size_t offset) {
        std::array<char, 8> bytes{'a', '%', '2', 'B', '+', '-', '-', '-'};
        const auto size = ruvia::decode_url_bytes({bytes.data(), 5}, std::span(bytes).subspan(offset), mode_type::form);
        return std::pair{size, bytes};
    };
    constexpr auto shifted = decode(1);
    EXPECT_FALSE(shifted.first);
    EXPECT_EQ(std::string_view(shifted.second.data(), shifted.second.size()), "a%2B+---");
    EXPECT_EQ(decode(1), shifted);
    constexpr auto in_place = decode(0);
    ASSERT_EQ(in_place.first, 3U);
    EXPECT_EQ(std::string_view(in_place.second.data(), *in_place.first), "a+ ");
    EXPECT_EQ(decode(0), in_place);
    constexpr auto adjacent = decode(5);
    ASSERT_EQ(adjacent.first, 3U);
    EXPECT_EQ(std::string_view(adjacent.second.data() + 5, *adjacent.first), "a+ ");
    EXPECT_EQ(decode(5), adjacent);
}

TEST(Ruvia, url_decode_requires_room_for_every_decoded_octet) {
    std::array<char, 2> output;
    EXPECT_FALSE(ruvia::decode_url_bytes("%41%42+", output, mode_type::form));
    ASSERT_EQ(ruvia::decode_url_bytes("%41%42", output, mode_type::form), 2U);
    EXPECT_EQ(std::string_view(output.data(), output.size()), "AB");
}

TEST(Ruvia, url_decode_percent) {
    using m_type = ruvia::url_decode_mode;
    EXPECT_EQ(url_decode("hello", m_type::percent).value(), std::string("hello"));
    EXPECT_EQ(url_decode("%41%42%43", m_type::percent).value(), std::string("ABC"));
    EXPECT_EQ(url_decode("a%2Fb", m_type::percent).value(), std::string("a/b"));
    EXPECT_EQ(url_decode("%00", m_type::percent).value(), std::string(1, '\0'));
    // '+' is literal in percent mode
    EXPECT_EQ(url_decode("a+b", m_type::percent).value(), std::string("a+b"));
}

TEST(Ruvia, url_decode_strict_form_rejects_malformed_escapes_without_changing_storage) {
    constexpr auto mode = ruvia::url_decode_mode::strict_form;
    EXPECT_EQ(url_decode("a+b%2Bc%00", mode).value(), std::string("a b+c\0", 6));
    EXPECT_TRUE(has_url_encoding("a+b", mode));
    EXPECT_TRUE(has_url_encoding(std::string(80, 'x') + "+", mode));
    for (const std::string_view input : {"%", "%0", "%GG", "a+b%2", "%41+%zz"}) {
        std::string storage("preserve");
        EXPECT_FALSE(decode_url_component(input, storage, mode).has_value());
        EXPECT_EQ(storage, "preserve");
    }
    std::string empty_storage;
    empty_storage.reserve(64);
    const auto capacity = empty_storage.capacity();
    const auto malformed = std::string(capacity, 'a') + "+%zz";
    EXPECT_FALSE(decode_url_component(malformed, empty_storage, mode).has_value());
    EXPECT_TRUE(empty_storage.empty());
    EXPECT_EQ(empty_storage.capacity(), capacity);

    std::string aliased("a+b%zz");
    EXPECT_FALSE(decode_url_component(aliased, aliased, mode).has_value());
    EXPECT_EQ(aliased, "a+b%zz");
    aliased.assign("a+b%2B");
    EXPECT_EQ(decode_url_component(aliased, aliased, mode).value(), "a b+");
    std::string storage("preserve");
    constexpr std::string_view literal("plain");
    EXPECT_EQ(decode_url_component(literal, storage, mode)->data(), literal.data());
    EXPECT_EQ(storage, "preserve");
}

TEST(Ruvia, url_component_encoding_escapes_every_non_unreserved_octet) {
    std::string input;
    std::string expected;
    for (unsigned int byte = 0; byte < 256; ++byte) {
        input.push_back(static_cast<char>(byte));
        if (ruvia::is_uri_unreserved_byte(static_cast<unsigned char>(byte))) {
            expected.push_back(static_cast<char>(byte));
        } else {
            ruvia::append_percent_byte(expected, static_cast<unsigned char>(byte));
        }
    }
    std::string storage("replace");
    EXPECT_EQ(ruvia::percent_encode_url_component(input, storage), expected);
    EXPECT_EQ(url_decode(storage, mode_type::percent).value(), input);
    constexpr std::string_view literal = "AZaz09-._~";
    EXPECT_EQ(ruvia::percent_encode_url_component(literal, storage).data(), literal.data());
    EXPECT_EQ(storage, expected);
    EXPECT_EQ(ruvia::percent_encode_url_component("", storage), "");
    EXPECT_EQ(storage, expected);
    EXPECT_EQ(ruvia::percent_encode_url_component("/?%20+#", storage), "%2F%3F%2520%2B%23");
    storage.assign("a+b%20/");
    EXPECT_EQ(ruvia::percent_encode_url_component(storage, storage), "a%2Bb%2520%2F");
    storage.clear();
    EXPECT_EQ(ruvia::percent_encode_url_component("a b", storage), "a%20b");
    storage.reserve(128);
    EXPECT_EQ(ruvia::percent_encode_url_component("a/b", storage), "a%2Fb");
}

TEST(Ruvia, percent_byte_decoding_rejects_out_of_range_and_truncated_triplets) {
    EXPECT_TRUE(ruvia::decode_percent_byte("a%2Fb", 1) == std::optional<unsigned char>('/'));
    EXPECT_TRUE(!ruvia::decode_percent_byte("abc", std::string_view::npos).has_value());
    EXPECT_TRUE(!ruvia::decode_percent_byte("abc", 3).has_value());
    EXPECT_TRUE(!ruvia::decode_percent_byte("%2", 0).has_value());
    EXPECT_TRUE(!ruvia::decode_percent_byte("%G0", 0).has_value());
    EXPECT_TRUE(!ruvia::decode_percent_byte("x20", 0).has_value());
}

TEST(Ruvia, uri_reference_encoding_borrows_or_writes_storage) {
    std::string storage("keep");
    constexpr std::string_view canonical = "/a%20b?x=1#frag";
    const auto unchanged = ruvia::percent_encode_uri_reference(canonical, storage);
    EXPECT_TRUE(unchanged.data() == canonical.data() && unchanged.size() == canonical.size());
    EXPECT_EQ(std::string_view(storage), std::string_view("keep"));

    const auto encoded = ruvia::percent_encode_uri_reference("/a b?x=%zz", storage);
    EXPECT_TRUE(encoded.data() == storage.data());
    EXPECT_EQ(encoded, std::string_view("/a%20b?x=%25zz"));

    // The reference may be the storage itself.
    storage.assign("/c d");
    EXPECT_EQ(ruvia::percent_encode_uri_reference(storage, storage), std::string_view("/c%20d"));
    EXPECT_EQ(std::string_view(storage), std::string_view("/c%20d"));

    const std::string segment(256, 'a');
    storage = "/a " + segment + "%2b#frag#" + segment + "%zz";
    EXPECT_EQ(ruvia::percent_encode_uri_reference(storage, storage), "/a%20" + segment + "%2b#frag%23" + segment + "%25zz");
}

TEST(Ruvia, url_decode_form_keeps_lone_percent_literally) {
    using m_type = ruvia::url_decode_mode;
    EXPECT_EQ(url_decode("100%", m_type::form).value_or("<none>"), std::string("100%"));
    EXPECT_EQ(url_decode("%zz+%41", m_type::form).value_or("<none>"), std::string("%zz A"));
    EXPECT_EQ(url_decode("%4%41", m_type::form).value_or("<none>"), std::string("%4A"));
}

TEST(Ruvia, url_decode_all_bytes_and_malformed_suffix) {
    using m_type = ruvia::url_decode_mode;
    constexpr std::string_view hex = "0123456789aBcDeF";
    std::string encoded;
    std::string expected;
    for (unsigned int byte = 0; byte < 256; ++byte) {
        encoded.push_back('%');
        encoded.push_back(hex[byte >> 4]);
        encoded.push_back(hex[byte & 15]);
        expected.push_back(static_cast<char>(byte));
    }
    for (const auto mode : {m_type::percent, m_type::form}) {
        const auto result_value = url_decode(encoded, mode);
        EXPECT_TRUE(result_value.has_value());
        if (result_value) {
            EXPECT_EQ(*result_value, expected);
        }
        for (const std::string_view suffix : {"%", "%0", "%xz"}) {
            const auto suffixed = url_decode(encoded + std::string(suffix), mode);
            if (mode == m_type::percent) {
                EXPECT_TRUE(!suffixed.has_value());
            } else {
                // WHATWG percent-decode keeps a '%' that starts no valid escape.
                EXPECT_TRUE(suffixed.has_value() && *suffixed == expected + std::string(suffix));
            }
        }
    }
}

TEST(Ruvia, url_validate_encoding) {
    using ruvia::is_valid_url_encoding;
    EXPECT_TRUE(is_valid_url_encoding("plain"));
    EXPECT_TRUE(is_valid_url_encoding("%41%42"));
    EXPECT_TRUE(!is_valid_url_encoding("%4"));
    EXPECT_TRUE(!is_valid_url_encoding("%zz"));
    EXPECT_TRUE(is_valid_url_encoding(""));
}

TEST(Ruvia, url_uri_paths_equivalent_and_ordered_by_canonical_form) {
    using ruvia::compare_uri_paths;
    using ruvia::uri_paths_equivalent;
    EXPECT_TRUE(uri_paths_equivalent("/users/admin", "/users/%61dmin"));
    EXPECT_TRUE(uri_paths_equivalent("/caf%C3%A9", "/caf%c3%a9"));
    EXPECT_TRUE(uri_paths_equivalent("/a:b", "/a%3Ab"));  // decoded, like route parameters
    EXPECT_TRUE(uri_paths_equivalent("", ""));
    EXPECT_TRUE(!uri_paths_equivalent("/a/b", "/a%2Fb"));  // an encoded slash is no separator
    EXPECT_TRUE(uri_paths_equivalent("/a%2fb", "/a%2Fb"));
    EXPECT_TRUE(!uri_paths_equivalent("/a+b", "/a%20b"));  // '+' is literal in a path
    EXPECT_TRUE(!uri_paths_equivalent("/api", "/apix"));
    EXPECT_TRUE(!uri_paths_equivalent("/%zz", "/%zz"));  // malformed escape
    EXPECT_TRUE(!uri_paths_equivalent("/%2", "/%2"));    // truncated escape

    EXPECT_EQ(compare_uri_paths("%61", "a"), 0);
    EXPECT_TRUE(compare_uri_paths("a", "%62") < 0);
    EXPECT_TRUE(compare_uri_paths("%62", "a") > 0);
    EXPECT_TRUE(compare_uri_paths("ab", "%61") > 0);
    EXPECT_TRUE(compare_uri_paths("a", "a%2F") < 0);
    // A separator orders after every octet, an encoded slash among them.
    EXPECT_TRUE(compare_uri_paths("a/", "a%FF") > 0);
    EXPECT_TRUE(compare_uri_paths("a%2F", "a/") < 0);
}

TEST(Ruvia, url_visit_pairs_splits_only_at_the_first_equals) {
    constexpr std::string_view input = "flag&key=a=b%26c&key==&tail";
    std::vector<std::pair<std::string_view, std::string_view>> pairs;
    EXPECT_TRUE(ruvia::visit_url_encoded_pairs(input, [&](std::string_view name, std::string_view value) {
        pairs.emplace_back(name, value);
    }));
    const std::vector<std::pair<std::string_view, std::string_view>> expected{{"flag", ""}, {"key", "a=b%26c"}, {"key", "="}, {"tail", ""}};
    EXPECT_EQ(pairs, expected);
}

TEST(Ruvia, url_visit_pairs_stops_early) {
    std::size_t visited = 0;
    const bool completed = ruvia::visit_url_encoded_pairs("a=1&b=2&c=3", [&visited](std::string_view, std::string_view) {
        return ++visited < 2;
    });
    EXPECT_TRUE(!completed);
    EXPECT_EQ(visited, std::size_t(2));
}

TEST(Ruvia, url_visit_pairs_skips_empty_segments) {
    std::vector<std::pair<std::string, std::string>> pairs;
    // Leading, doubled, and trailing '&' produce empty segments that must NOT yield ("","") pairs.
    (void)ruvia::visit_url_encoded_pairs("&a=1&&b=2&", [&](std::string_view n, std::string_view v) {
        pairs.emplace_back(std::string(n), std::string(v));
    });
    EXPECT_EQ(pairs.size(), std::size_t(2));
    if (pairs.size() == 2) {
        EXPECT_EQ(pairs[0].first, std::string("a"));
        EXPECT_EQ(pairs[1].first, std::string("b"));
    }
    // A key with an empty value ("k=") is still a real field and must be kept.
    std::vector<std::pair<std::string, std::string>> kept;
    (void)ruvia::visit_url_encoded_pairs("k=&&=v&&=&&", [&](std::string_view n, std::string_view v) {
        kept.emplace_back(std::string(n), std::string(v));
    });
    const std::vector<std::pair<std::string, std::string>> expected{{"k", ""}, {"", "v"}, {"", ""}};
    EXPECT_EQ(kept, expected);
}

TEST(Ruvia, url_visit_pairs_preserves_empty_segments_including_empty_input) {
    std::vector<std::pair<std::string_view, std::string_view>> pairs;
    const auto collect = [&](std::string_view name, std::string_view value) {
        pairs.emplace_back(name, value);
    };
    EXPECT_TRUE(ruvia::visit_url_encoded_pairs("&a=1&&=x&b=&", collect, ruvia::url_empty_pair_policy::preserve));
    ASSERT_EQ(pairs.size(), std::size_t{6});
    EXPECT_EQ(pairs[0].first, "");
    EXPECT_EQ(pairs[1].first, "a");
    EXPECT_EQ(pairs[1].second, "1");
    EXPECT_EQ(pairs[2].first, "");
    EXPECT_EQ(pairs[3].second, "x");
    EXPECT_EQ(pairs[4].first, "b");
    EXPECT_EQ(pairs[5].first, "");
    pairs.clear();
    EXPECT_TRUE(ruvia::visit_url_encoded_pairs("", collect));
    EXPECT_TRUE(pairs.empty());
    EXPECT_TRUE(ruvia::visit_url_encoded_pairs("", collect, ruvia::url_empty_pair_policy::preserve));
    ASSERT_EQ(pairs.size(), std::size_t{1});
    EXPECT_TRUE(pairs[0].first.empty() && pairs[0].second.empty());
    pairs.clear();
    EXPECT_TRUE(ruvia::visit_url_encoded_pairs("&&", collect, ruvia::url_empty_pair_policy::preserve));
    EXPECT_EQ(pairs.size(), std::size_t{3});
    std::size_t visited = 0;
    EXPECT_FALSE(ruvia::visit_url_encoded_pairs("&a=1", [&](std::string_view, std::string_view) {
        ++visited;
        return false;
    }, ruvia::url_empty_pair_policy::preserve));
    EXPECT_EQ(visited, std::size_t{1});
}

TEST(Ruvia, has_url_encoding_handles_binary_components) {
    std::string value(129, 'a');
    for (std::size_t position = 0; position < value.size(); ++position) {
        for (unsigned int byte = 0; byte < 256; ++byte) {
            value[position] = static_cast<char>(byte);
            EXPECT_EQ(has_url_encoding(value, mode_type::percent), byte == '%');
            EXPECT_EQ(has_url_encoding(value, mode_type::form), byte == '%' || byte == '+');
        }
        value[position] = 'a';
    }
}

TEST(Ruvia, has_url_encoding_respects_component_bounds) {
    const std::string storage = "%+" + std::string(129, 'a') + "+%";
    const auto value = std::string_view(storage).substr(2, 129);
    for (const auto mode : {mode_type::percent, mode_type::form}) {
        EXPECT_TRUE(!has_url_encoding(value, mode));
        EXPECT_TRUE(!has_url_encoding(value.substr(0, 0), mode));
        EXPECT_TRUE(!has_url_encoding(value.substr(value.size()), mode));
    }
    const std::string_view binary("a\0b%00c", 7);
    EXPECT_TRUE(has_url_encoding(binary, mode_type::percent));
    EXPECT_TRUE(has_url_encoding(binary, mode_type::form));
}

TEST(Ruvia, no_encoding_means_decode_borrows_the_input) {
    // Callers size their decoded-storage reservations with has_url_encoding:
    // a component it reports unencoded is returned as the input itself.
    std::string storage;
    for (const std::string_view value : {std::string_view(""), std::string_view("plain"), std::string_view("a/b?c=d"), std::string_view("no-plus")}) {
        for (const auto mode : {mode_type::percent, mode_type::form}) {
            EXPECT_TRUE(!has_url_encoding(value, mode));
            const auto decoded = decode_url_component(value, storage, mode);
            EXPECT_TRUE(decoded.has_value() && decoded->data() == value.data() && decoded->size() == value.size());
        }
    }
    EXPECT_TRUE(storage.empty());
}

TEST(Ruvia, hex_nibbles_decode_and_encode_ascii_digits) {
    EXPECT_EQ(ruvia::decode_hex_nibble('0'), 0);
    EXPECT_EQ(ruvia::decode_hex_nibble('a'), 10);
    EXPECT_EQ(ruvia::decode_hex_nibble('F'), 15);
    EXPECT_EQ(ruvia::decode_hex_nibble('g'), -1);
    EXPECT_EQ(ruvia::lower_hex_digit(15), 'f');
    EXPECT_EQ(ruvia::upper_hex_digit(15), 'F');
}

TEST(Ruvia, hex_encode_accepts_output_overlapping_input) {
    constexpr std::string_view text =
        "ab\x01\xff"
        "cdef";
    constexpr std::size_t input_start = 16;
    for (std::size_t size = 0; size <= text.size(); ++size) {
        const auto input = text.substr(0, size);
        std::string expected(2 * size, '\0');
        const auto expected_view = ruvia::encode_lower_hex(std::span<char>(expected), ruvia::as_bytes(input));
        EXPECT_EQ(expected_view, expected);
        // Every output start from wholly before to wholly after the input,
        // including in place and starts inside it.
        for (auto output_start = input_start - expected.size(); output_start <= input_start + size; ++output_start) {
            std::array<char, 48> buffer{};
            input.copy(buffer.data() + input_start, size);
            const auto encoded = ruvia::encode_lower_hex(std::span<char>(buffer).subspan(output_start), ruvia::as_bytes(std::string_view(buffer.data() + input_start, size)));
            EXPECT_EQ(encoded.data() + encoded.size(), buffer.data() + output_start + expected.size());
            EXPECT_EQ(encoded, expected);
        }
    }
}

TEST(Ruvia, hex_append_accepts_input_aliasing_the_output) {
    std::string whole("\x01\xab");
    whole.shrink_to_fit();
    ruvia::append_lower_hex(whole, ruvia::as_bytes(std::string_view(whole)));
    EXPECT_EQ(std::string_view(whole),
        std::string_view("\x01\xab"
                         "01ab"));

    // A long prefix forces reallocation while the source is a strict subrange.
    std::string part(std::string(64, 'z') + "\xff");
    part.shrink_to_fit();
    const std::span<const unsigned char> tail(reinterpret_cast<const unsigned char*>(part.data()) + 63, 2);
    ruvia::append_lower_hex(part, ruvia::as_bytes(tail));
    EXPECT_EQ(std::string_view(part).substr(65), std::string_view("7aff"));

    // The terminating NUL is readable input: it ends where the digits begin.
    std::string terminated("A");
    terminated.shrink_to_fit();
    ruvia::append_lower_hex(terminated, ruvia::as_bytes(std::string_view(terminated.data(), terminated.size() + 1)));
    EXPECT_EQ(std::string_view(terminated), std::string_view("A4100"));

    // A full string reallocates while the NUL-only input borrows the old buffer.
    std::string nul_only("A");
    nul_only.resize(nul_only.capacity(), 'B');
    const auto filled = nul_only.size();
    ruvia::append_lower_hex(nul_only, ruvia::as_bytes(std::string_view(nul_only.data() + filled, 1)));
    EXPECT_EQ(nul_only.size(), filled + 2);
    EXPECT_EQ(std::string_view(nul_only).substr(filled - 1), std::string_view("B00"));
}

TEST(Ruvia, bulk_hex_decode_checks_lengths_characters_and_overlap) {
    std::array<std::uint8_t, 4> bytes{};
    EXPECT_EQ(ruvia::decode_hex("00aBfF19", ruvia::as_mutable_bytes(std::span(bytes))), std::optional<std::size_t>{4});
    EXPECT_EQ(bytes, (std::array<std::uint8_t, 4>{0, 0xAB, 0xFF, 0x19}));
    EXPECT_EQ(ruvia::decode_hex("", {}), std::optional<std::size_t>{0});
    for (const std::string_view invalid : {"0", "000", "0g", "g0", " 0", "00\n0"}) {
        EXPECT_FALSE(ruvia::decode_hex(invalid, ruvia::as_mutable_bytes(std::span(bytes))).has_value());
    }
    bytes.fill(0xAA);
    EXPECT_FALSE(ruvia::decode_hex("0000000000", ruvia::as_mutable_bytes(std::span(bytes))).has_value());
    EXPECT_EQ(bytes[0], 0xAA);
    std::array<std::uint8_t, 12> aliased{'4', '1', '4', '2', '4', '3'};
    const std::string_view input(reinterpret_cast<const char*>(aliased.data()), 6);
    EXPECT_FALSE(ruvia::decode_hex(input, ruvia::as_mutable_bytes(std::span(aliased).subspan(1))).has_value());
    EXPECT_EQ(aliased[1], '1');
    EXPECT_EQ(ruvia::decode_hex(input, ruvia::as_mutable_bytes(std::span(aliased))), std::optional<std::size_t>{3});
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(aliased.data()), 3), "ABC");
    EXPECT_TRUE(ruvia::is_lower_hex("0123456789abcdef", 16));
    EXPECT_TRUE(ruvia::is_lower_hex("", 0));
    EXPECT_FALSE(ruvia::is_lower_hex("ab", 4));
    EXPECT_FALSE(ruvia::is_lower_hex("AB", 2));
    EXPECT_FALSE(ruvia::is_lower_hex(std::string_view("a\0", 2), 2));
}

TEST(Ruvia, upper_hex_encoding_and_append_support_aliasing) {
    constexpr std::string_view input = "\x01\xAB\xFF";
    for (std::size_t offset = 0; offset <= 15; ++offset) {
        std::array<char, 24> storage{};
        input.copy(storage.data() + 6, input.size());
        const auto encoded = ruvia::encode_upper_hex(std::span<char>(storage).subspan(offset), ruvia::as_bytes(std::string_view(storage.data() + 6, input.size())));
        EXPECT_EQ(encoded.data() + encoded.size(), storage.data() + offset + 6);
        EXPECT_EQ(encoded, "01ABFF");
    }
    std::string output(64, 'x');
    output.back() = '\xFF';
    output.shrink_to_fit();
    ruvia::append_upper_hex(output, ruvia::as_bytes(std::string_view(output).substr(63)));
    EXPECT_EQ(std::string_view(output).substr(64), "FF");
    std::string terminated("A");
    ruvia::append_upper_hex(terminated, ruvia::as_bytes(std::string_view(terminated.data(), terminated.size() + 1)));
    EXPECT_EQ(terminated, "A4100");
}

TEST(Ruvia, utf8_prefix_keeps_only_complete_valid_code_points) {
    constexpr std::string_view input = "A\xC2\xA2\xE2\x82\xAC\xF0\x90\x8D\x88Z";
    constexpr std::array<std::size_t, 12> lengths{0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10, 11};
    for (std::size_t limit = 0; limit < lengths.size(); ++limit) {
        const auto prefix = ruvia::utf8_prefix(input, limit);
        EXPECT_EQ(prefix.data(), input.data());
        EXPECT_EQ(prefix, input.substr(0, lengths[limit]));
    }
    EXPECT_EQ(ruvia::utf8_prefix(input, (std::numeric_limits<std::size_t>::max)()), input);
    EXPECT_EQ(ruvia::utf8_prefix("", 10), "");
    constexpr std::string_view binary("A\0B", 3);
    EXPECT_EQ(ruvia::utf8_prefix(binary, 3), binary);
    for (const std::string_view invalid : {"\x80", "\xC0\xAF", "\xC2", "\xE0\x80\x80", "\xED\xA0\x80", "\xF0\x80\x80\x80", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xE2\x82"}) {
        const std::string text = "ok" + std::string(invalid) + "tail";
        EXPECT_EQ(ruvia::utf8_prefix(text, text.size()), "ok");
        EXPECT_EQ(ruvia::utf8_prefix(invalid, invalid.size()), "");
    }
}

namespace {

std::string encode(std::string_view input, ruvia::base64_padding padding = ruvia::base64_padding::required) {
    std::string output(ruvia::base64_encoded_size(input.size(), padding), '\0');
    const auto encoded = ruvia::base64_encode(std::span<char>(output), ruvia::as_bytes(input), ruvia::base64_charset::standard, padding);
    EXPECT_EQ(encoded, output);
    return output;
}

}  // namespace

TEST(Ruvia, http_base64_encodes_with_standard_alphabet_and_padding) {
    EXPECT_EQ(encode(""), std::string(""));
    EXPECT_EQ(encode("f"), std::string("Zg=="));
    EXPECT_EQ(encode("fo"), std::string("Zm8="));
    EXPECT_EQ(encode("foo"), std::string("Zm9v"));
    EXPECT_EQ(encode("foobar"), std::string("Zm9vYmFy"));
    EXPECT_EQ(encode("\xfb\xff"), std::string("+/8="));
}

TEST(Ruvia, http_base64_encode_accepts_output_overlapping_input) {
    constexpr std::string_view text = "abcdefghij";
    constexpr std::size_t input_start = 16;
    for (const auto padding : {ruvia::base64_padding::required, ruvia::base64_padding::forbidden}) {
        for (std::size_t size = 0; size <= text.size(); ++size) {
            const auto input = text.substr(0, size);
            const auto expected = encode(input, padding);
            // Every output start from wholly before to wholly after the input,
            // including in place and starts inside it.
            for (auto output_start = input_start - expected.size(); output_start <= input_start + size; ++output_start) {
                std::array<char, 48> buffer{};
                input.copy(buffer.data() + input_start, size);
                const auto encoded = ruvia::base64_encode(std::span<char>(buffer).subspan(output_start), ruvia::as_bytes(std::string_view(buffer.data() + input_start, size)), ruvia::base64_charset::standard, padding);
                EXPECT_EQ(encoded, expected);
                EXPECT_EQ(std::string(buffer.data() + output_start, expected.size()), expected);
            }
        }
    }
}

TEST(Ruvia, http_base64_encoded_size_preserves_padding_at_numeric_boundaries) {
    constexpr auto maximum = (std::numeric_limits<std::size_t>::max)();
    constexpr auto maximum_groups = maximum / 4;
    constexpr auto maximum_input = maximum_groups * 3;
    constexpr auto maximum_output = maximum_groups * 4;
    constexpr auto small_output = ruvia::base64_encoded_size(4);
    EXPECT_EQ(small_output, std::size_t{8});
    for (const auto input_size : {maximum_input - 2, maximum_input - 1, maximum_input}) {
        EXPECT_EQ(ruvia::base64_encoded_size(input_size), maximum_output);
    }
    for (const auto input_size : {maximum_input + 1, maximum - 1, maximum}) {
        bool rejected = false;
        try {
            (void)ruvia::base64_encoded_size(input_size);
        } catch (const std::length_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
}

TEST(Ruvia, http_base64_unpadded_size_uses_actual_tail_at_numeric_boundary) {
    constexpr auto maximum = (std::numeric_limits<std::size_t>::max)();
    constexpr auto groups = maximum / 4;
    constexpr auto forbidden = ruvia::base64_padding::forbidden;
    EXPECT_EQ(ruvia::base64_encoded_size(3 * groups + 1, forbidden), maximum - 1);
    EXPECT_EQ(ruvia::base64_encoded_size(3 * groups + 2, forbidden), maximum);
    bool rejected = false;
    try {
        (void)ruvia::base64_encoded_size(3 * groups + 3, forbidden);
    } catch (const std::length_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, http_base64_decodes_single_characters_per_alphabet) {
    for (std::size_t i = 0; i < ruvia::base64_alphabet.size(); ++i) {
        EXPECT_EQ(ruvia::base64_decode_char(ruvia::base64_alphabet[i]), static_cast<int>(i));
        EXPECT_EQ(ruvia::base64_url_decode_char(ruvia::base64_url_alphabet[i]), static_cast<int>(i));
    }
    EXPECT_EQ(ruvia::base64_decode_char('='), -1);
    EXPECT_EQ(ruvia::base64_decode_char('-'), -1);
    EXPECT_EQ(ruvia::base64_url_decode_char('+'), -1);
    EXPECT_EQ(ruvia::base64_url_decode_char('/'), -1);
    EXPECT_EQ(ruvia::base64_url_decode_char('='), -1);
}

TEST(Ruvia, http_base64_decode_rejects_output_overwriting_unread_input) {
    constexpr auto standard = ruvia::base64_decode_charset::standard;
    constexpr auto required = ruvia::base64_decode_padding::required;
    const auto decoded_text = [](const std::uint8_t* bytes, std::size_t size) {
        return std::string(reinterpret_cast<const char*>(bytes), size);
    };

    std::uint8_t shifted[16] = {'Q', 'U', 'J', 'D', 'R', 'E', 'V', 'G'};
    const std::string_view shifted_input(reinterpret_cast<const char*>(shifted), 8);
    EXPECT_TRUE(!ruvia::base64_decode(shifted_input, ruvia::as_mutable_bytes(std::span(shifted + 4, 6)), standard, required));
    EXPECT_EQ(decoded_text(shifted, 8), std::string("QUJDREVG"));

    std::uint8_t in_place[8] = {'Q', 'U', 'J', 'D', 'R', 'E', 'V', 'G'};
    const std::string_view in_place_input(reinterpret_cast<const char*>(in_place), 8);
    const auto in_place_size = ruvia::base64_decode(in_place_input, ruvia::as_mutable_bytes(std::span(in_place)), standard, required);
    EXPECT_TRUE(in_place_size && *in_place_size == 6);
    EXPECT_EQ(decoded_text(in_place, 6), std::string("ABCDEF"));

    std::uint8_t after[16] = {'Q', 'U', 'J', 'D', 'R', 'E', 'V', 'G'};
    const std::string_view after_input(reinterpret_cast<const char*>(after), 8);
    const auto after_size = ruvia::base64_decode(after_input, ruvia::as_mutable_bytes(std::span(after + 8, 8)), standard, required);
    EXPECT_TRUE(after_size && *after_size == 6);
    EXPECT_EQ(decoded_text(after + 8, 6), std::string("ABCDEF"));
}

TEST(Ruvia, http_base64_accepts_both_alphabets_and_optional_complete_padding) {
    constexpr auto both = ruvia::base64_decode_charset::both;
    constexpr auto optional = ruvia::base64_decode_padding::optional;
    std::array<std::uint8_t, 8> output{};
    const auto output_bytes = ruvia::as_mutable_bytes(std::span(output));
    for (const std::string_view text : {"+/8=", "-_8=", "+_8=", "-/8=", "+/8", "-_8", "+_8", "-/8"}) {
        EXPECT_EQ(ruvia::base64_decode(text, output_bytes, both, optional), std::optional<std::size_t>{2});
        EXPECT_EQ(output[0], 0xFB);
        EXPECT_EQ(output[1], 0xFF);
    }
    for (const std::string_view text : {"", "Zg", "Zg==", "Zm8", "Zm8=", "Zm9v"}) {
        EXPECT_TRUE(ruvia::base64_decode(text, output_bytes, both, optional).has_value());
    }
    for (const std::string_view text : {"Z", "Zg=", "Zg===", "Zg==x", "=Zg=", "Zm=8", "Zh", "Zh==", "Zm9", "Zm9=", "Zg\n", "Zg== ", "====", "A==="}) {
        EXPECT_FALSE(ruvia::base64_decode(text, output_bytes, both, optional).has_value());
    }
    EXPECT_FALSE(ruvia::base64_decode("Zg", {}, both, optional).has_value());
    EXPECT_FALSE(ruvia::base64_decode("-_8=", output_bytes, ruvia::base64_decode_charset::standard, optional).has_value());
    EXPECT_FALSE(ruvia::base64_decode("+/8=", output_bytes, ruvia::base64_decode_charset::url_safe, optional).has_value());
    EXPECT_FALSE(ruvia::base64_decode("Zg", output_bytes, both, ruvia::base64_decode_padding::required).has_value());
    EXPECT_FALSE(ruvia::base64_decode("Zg==", output_bytes, both, ruvia::base64_decode_padding::forbidden).has_value());
}

TEST(Ruvia, http_base64_encoding_rejects_decode_only_options_before_writing) {
    static_assert(![]<typename charset_type = ruvia::base64_charset> {
        return requires { charset_type::both; };
    }());
    static_assert(![]<typename padding_type = ruvia::base64_padding> {
        return requires { padding_type::optional; };
    }());
    std::array<char, 4> output{'k', 'e', 'e', 'p'};
    const std::array<std::byte, 1> input{std::byte{'f'}};
    EXPECT_THROW((void)ruvia::base64_encode(output, input, static_cast<ruvia::base64_charset>(2)), std::invalid_argument);
    EXPECT_THROW((void)ruvia::base64_encode(output, input, ruvia::base64_charset::standard, static_cast<ruvia::base64_padding>(2)), std::invalid_argument);
    EXPECT_THROW((void)ruvia::base64_encoded_size(0, static_cast<ruvia::base64_padding>(2)), std::invalid_argument);
    EXPECT_EQ(std::string_view(output.data(), output.size()), "keep");
}

namespace {

using ruvia::http_ascii_equals_ignore_case;

}  // namespace

TEST(Ruvia, http_ascii_equals_ignore_case_folds_only_letters) {
    EXPECT_TRUE(http_ascii_equals_ignore_case("Text/HTML", "text/html"));
    EXPECT_TRUE(http_ascii_equals_ignore_case("", ""));
    EXPECT_TRUE(!http_ascii_equals_ignore_case("abc", "abcd"));
    EXPECT_TRUE(!http_ascii_equals_ignore_case("abc", "abd"));

    EXPECT_TRUE(!http_ascii_equals_ignore_case("[", "{"));
    EXPECT_TRUE(!http_ascii_equals_ignore_case("@", "`"));

    EXPECT_TRUE(http_ascii_equals_ignore_case(std::string_view("\xC3\xA9", 2), std::string_view("\xC3\xA9", 2)));
    EXPECT_TRUE(!http_ascii_equals_ignore_case(std::string_view("\xC3\xA9", 2), std::string_view("\xC3\x89", 2)));
}

TEST(Ruvia, number_format_decimal_width_and_string_output) {
    EXPECT_EQ(ruvia::decimal_size(0), std::size_t{1});
    EXPECT_EQ(ruvia::decimal_size(999), std::size_t{3});
    EXPECT_EQ(ruvia::decimal_size((std::numeric_limits<std::uint64_t>::max)()), std::size_t{20});

    std::string output;
    ruvia::append_number(output, std::int64_t{-42}, "format failure");
    ruvia::append_number(output, std::uint64_t{123}, "format failure");
    EXPECT_EQ(output, "-42123");
    ruvia::append_finite_number(output, 1.5, "nonfinite", "format failure");
    EXPECT_EQ(output, "-421231.5");
}

TEST(Ruvia, number_format_rejects_nonfinite_without_modifying_output) {
    std::string output("prefix");
    bool rejected = false;
    try {
        ruvia::append_finite_number(output, std::numeric_limits<double>::infinity(), "nonfinite", "format failure");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    EXPECT_EQ(output, "prefix");
}

TEST(Ruvia, number_format_signed_extremes) {
    std::string output;
    ruvia::append_decimal(output, (std::numeric_limits<std::int64_t>::min)());
    EXPECT_EQ(output, "-9223372036854775808");
    output.clear();
    ruvia::append_decimal(output, (std::numeric_limits<std::int64_t>::max)());
    EXPECT_EQ(output, "9223372036854775807");
}

TEST(RuviaHttpPublicApi, no_transform_detection_and_encoder_memory_cap) {
    // Quote-aware Cache-Control: no-transform detection.
    EXPECT_FALSE(ruvia::has_http_cache_no_transform("public, ext=\"a, no-transform, b\", max-age=60"));
    EXPECT_TRUE(ruvia::has_http_cache_no_transform("public, ext=\"a, b\", no-transform, max-age=60"));

    // Exhausted native codec memory cap throws std::bad_alloc.
    EXPECT_THROW((void)ruvia::http_content_encoder(ruvia::http_content_coding::gzip, {.max_memory_bytes_ = 64}), std::bad_alloc);
}

TEST(RuviaHttpPublicApi, media_type_compressibility_allowlist) {
    EXPECT_TRUE(ruvia::is_http_media_type_compressible("text/html; charset=utf-8"));
    EXPECT_TRUE(ruvia::is_http_media_type_compressible("application/problem+json"));
    EXPECT_TRUE(ruvia::is_http_media_type_compressible("application/wasm"));
    EXPECT_FALSE(ruvia::is_http_media_type_compressible("application/zip"));
    EXPECT_FALSE(ruvia::is_http_media_type_compressible("image/png"));
}

TEST(Ruvia, request_body_failures_own_cross_runtime_http_errors) {
    const auto too_large = ruvia::http_request_body_size_failure(5, protocol_byte_limit::limited(4));
    EXPECT_TRUE(too_large.has_value());
    if (too_large) {
        const auto error = ruvia::make_http_protocol_error(*too_large);
        EXPECT_EQ(error.status(), ruvia::http_status::content_too_large);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("request body is too large"));
    }
    EXPECT_TRUE(!ruvia::http_request_body_addition_failure(2, 2, protocol_byte_limit::limited(4)));
    EXPECT_TRUE(ruvia::http_request_body_addition_failure(2, 3, protocol_byte_limit::limited(4)).has_value());

    const auto incomplete = ruvia::make_http_protocol_error(ruvia::http_request_body_failure::incomplete);
    EXPECT_EQ(incomplete.status(), ruvia::http_status::bad_request);
    EXPECT_EQ(std::string_view(incomplete.what()), std::string_view("incomplete request body"));
}

TEST(RuviaHttpPublicApi, request_body_decodes_mixed_case_deflate_content_encoding) {
    constexpr std::string_view plain = "Release notes for today.\n";
    const auto compressed = zlib_deflate_compress(plain);
    ASSERT_FALSE(compressed.empty());
    std::string wire =
        "POST /notes HTTP/1.1\r\nHost: example.test\r\n"
        "cOnTeNt-EnCoDiNg: DeFlAtE\r\nContent-Length: ";
    wire.append(std::to_string(compressed.size())).append("\r\n\r\n").append(compressed);
    const auto parsed = parse_http1_request_message(wire);
    ASSERT_TRUE(parsed.complete());

    const auto coding = ruvia::parse_http_request_content_coding(parsed.state_.request());
    ASSERT_EQ(coding.invalid(), nullptr);
    ASSERT_EQ(coding.unsupported(), nullptr);
    const auto decoded_body = decode_http_content(coding.codings(), parsed.body_, {.max_decoded_bytes_ = decoded_body_limit});
    ASSERT_TRUE(decoded_body.has_value());
    EXPECT_EQ(*decoded_body, plain);
}

TEST(RuviaHttpPublicApi, request_body_decodes_brotli_wrapped_gzip_members_across_utf8_boundary) {
    constexpr std::string_view plain = "Caf\xc3\xa9 du matin.\n";
    // Split é between gzip members; only the reassembled representation is UTF-8 text.
    constexpr auto split = std::string_view("Caf\xc3").size();
    auto members = gzip_compress(plain.substr(0, split));
    const auto second = gzip_compress(plain.substr(split));
    ASSERT_FALSE(members.empty());
    ASSERT_FALSE(second.empty());
    members.append(second);
    const auto compressed = brotli_compress(members);
    ASSERT_FALSE(compressed.empty());

    std::string wire =
        "POST /notes HTTP/1.1\r\nHost: example.test\r\n"
        "Content-Encoding: GZip\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "content-encoding: Br\r\nContent-Length: ";
    wire.append(std::to_string(compressed.size())).append("\r\n\r\n").append(compressed);
    const auto parsed = parse_http1_request_message(wire);
    ASSERT_TRUE(parsed.complete());

    const auto coding = ruvia::parse_http_request_content_coding(parsed.state_.request());
    ASSERT_EQ(coding.invalid(), nullptr);
    ASSERT_EQ(coding.unsupported(), nullptr);
    const auto decoded_body = decode_http_content(coding.codings(), parsed.body_, {.max_decoded_bytes_ = decoded_body_limit});
    ASSERT_TRUE(decoded_body.has_value());
    EXPECT_EQ(*decoded_body, plain);
}

TEST(Ruvia, request_body_gzip_bomb_rejected) {
    const std::string big(1u << 20, 'a');  // 1 MiB, compresses to a tiny gzip
    const std::string gz = gzip_compress(big);
    // A small cap must stop the expansion, not decode the whole megabyte.
    EXPECT_TRUE(decode_error(http_content_coding::gzip, gz, 1024) == http_content_decode_error::decoded_size_exceeded);
}

TEST(Ruvia, request_body_gzip_truncated_rejected) {
    const std::string plain(4096, 'q');
    std::string gz = gzip_compress(plain);
    EXPECT_TRUE(gz.size() > 6);
    gz.resize(gz.size() - 6);  // cut into the gzip trailer -> incomplete stream
    EXPECT_TRUE(decode_error(http_content_coding::gzip, gz) == http_content_decode_error::invalid_content);
}

TEST(Ruvia, request_body_gzip_rejects_bytes_after_the_last_member) {
    std::string encoded = gzip_compress("complete");
    encoded.append("not-a-gzip-member");
    EXPECT_TRUE(decode_error(http_content_coding::gzip, encoded) == http_content_decode_error::invalid_content);
}

TEST(Ruvia, request_body_zstd_bomb_rejected) {
    const std::string big(1u << 20, 'a');  // 1 MiB, compresses to a tiny zstd frame
    const std::string zz = zstd_compress(big);
    EXPECT_TRUE(!zz.empty());
    // A small cap must stop the expansion mid-stream, not decode the whole megabyte.
    EXPECT_TRUE(decode_error(http_content_coding::zstd, zz, 1024) == http_content_decode_error::decoded_size_exceeded);
}

TEST(Ruvia, request_body_zstd_rejects_bytes_after_the_last_frame) {
    std::string encoded = zstd_compress("complete");
    encoded.append("not-a-zstd-frame");
    EXPECT_TRUE(decode_error(http_content_coding::zstd, encoded) == http_content_decode_error::invalid_content);
}

TEST(Ruvia, http_request_content_decode_errors_own_protocol_failure_status) {
    constexpr std::array gzip{http_content_coding::gzip};
    constexpr std::array identity{http_content_coding::identity};
    constexpr std::array invalid_coding{static_cast<http_content_coding>(255)};
    const auto check_protocol_error = [&](std::span<const http_content_coding> codings, std::string_view body, std::size_t max_bytes, ruvia::http_status_code expected_status) {
        const auto result_value = decode_http_content(codings, body, {.max_decoded_bytes_ = max_bytes});
        EXPECT_FALSE(result_value.has_value());
        if (!result_value) {
            EXPECT_EQ(ruvia::make_http_protocol_error(result_value.error(), ruvia::http_coding_field::content_encoding).status(), expected_status);
        }
    };
    check_protocol_error(gzip, "not-gzip", 1024, ruvia::http_status::bad_request);
    check_protocol_error(identity, "too large", 4, ruvia::http_status::content_too_large);
    check_protocol_error(invalid_coding, {}, 1024, ruvia::http_status::unsupported_media_type);
    // The stack is unsupported independently of the outer representation,
    // including when the native budget would not admit its first decoder.
    constexpr std::array unknown_inner{invalid_coding.front(), http_content_coding::gzip};
    constexpr std::array unknown_before_identity{invalid_coding.front(), http_content_coding::identity};
    check_protocol_error(unknown_inner, "not-gzip", 1024, ruvia::http_status::unsupported_media_type);
    check_protocol_error(unknown_before_identity, "too large", 4, ruvia::http_status::unsupported_media_type);
    ruvia::http_codec_memory exhausted(0);
    const auto unsupported = decode_http_content(unknown_inner, "x", {.memory_ = &exhausted});
    ASSERT_FALSE(unsupported);
    EXPECT_EQ(unsupported.error(), ruvia::http_content_decode_error::unsupported_coding);

    EXPECT_THROW((void)ruvia::http_content_decoder(http_content_coding::gzip, {.max_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)decode_http_content(gzip, {}, {.max_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_content_encoder(http_content_coding::gzip, {.max_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_content_codecs({.max_memory_bytes_ = 0}), std::invalid_argument);

    std::vector<http_content_coding> too_many_codings(ruvia::max_content_codings + 1, http_content_coding::identity);
    const auto excessive_layers = decode_http_content(too_many_codings, "ok");
    ASSERT_FALSE(excessive_layers.has_value());
    EXPECT_EQ(excessive_layers.error(), ruvia::http_content_decode_error::unsupported_coding);
}

}  // namespace content_coding_tests
