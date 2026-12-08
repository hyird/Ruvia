#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_io_buffer.h"

namespace {

void write_text(std::span<char> target, std::string_view value) {
    std::memcpy(target.data(), value.data(), value.size());
}

}  // namespace

TEST(Ruvia, io_buffer_publishes_only_committed_bytes) {
    {
        ruvia::http_io_buffer buffer;
        EXPECT_TRUE(buffer.empty());
        auto space = buffer.prepare(16);
        EXPECT_EQ(space.size(), std::size_t{16});
        EXPECT_TRUE(buffer.empty());
        write_text(space, "hello");
        buffer.commit(5);
        EXPECT_EQ(buffer.view(), "hello");
        EXPECT_TRUE(buffer.capacity() >= std::size_t{16});
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            buffer.commit(buffer.capacity());
        }));
        EXPECT_EQ(buffer.view(), "hello");
    }
}

TEST(Ruvia, io_buffer_growth_preserves_readable_bytes_and_rejects_unaddressable_space) {
    ruvia::http_io_buffer buffer;
    buffer.append("abc");
    write_text(buffer.prepare(1), "d");
    buffer.commit(1);
    EXPECT_EQ(buffer.view(), "abcd");
    const std::string large(100, 'x');
    buffer.append(large);
    EXPECT_EQ(buffer.view(), "abcd" + large);
    EXPECT_THROW((void)buffer.prepare(static_cast<std::size_t>(-1)), std::length_error);
    EXPECT_EQ(buffer.view(), "abcd" + large);
}

TEST(Ruvia, io_buffer_predicts_capacity_without_invalidating_readable_bytes) {
    ruvia::http_io_buffer buffer;
    buffer.reserve(8);
    buffer.append("abcdef");
    buffer.consume(4);

    const auto readable = buffer.view();
    EXPECT_EQ(buffer.capacity_after_write(0), 8u);
    EXPECT_EQ(buffer.capacity_after_write(3), 8u);
    EXPECT_EQ(buffer.view().data(), readable.data());
    EXPECT_EQ(buffer.view(), "ef");

    write_text(buffer.prepare(3), "ghi");
    buffer.commit(3);
    EXPECT_EQ(buffer.capacity(), 8u);
    const auto grown = buffer.capacity_after_write(4);
    EXPECT_GE(grown, 9u);
    EXPECT_EQ(buffer.capacity(), 8u);
    buffer.append("jklm");
    EXPECT_EQ(buffer.capacity(), grown);
    EXPECT_EQ(buffer.view(), "efghijklm");

    EXPECT_THROW((void)buffer.capacity_after_write(static_cast<std::size_t>(-1)), std::length_error);
    EXPECT_EQ(buffer.capacity(), grown);
    EXPECT_EQ(buffer.view(), "efghijklm");
}

TEST(Ruvia, io_buffer_append_accepts_its_own_bytes) {
    ruvia::http_io_buffer buffer;
    buffer.reserve(8);
    buffer.append("abcdef");
    // Fits the tail.
    buffer.append(buffer.view().substr(0, 2));
    EXPECT_EQ(buffer.view(), "abcdefab");
    // Needs new storage while the source lives in the old one.
    buffer.append(buffer.view());
    EXPECT_EQ(buffer.view(), "abcdefababcdefab");
    // Needs the room of the consumed prefix while the source lies inside it.
    ruvia::http_io_buffer window;
    window.reserve(8);
    window.append("abcdefgh");
    const auto consumed = window.view();
    window.consume(6);
    window.append(consumed.substr(0, 4));
    EXPECT_EQ(window.view(), "ghabcd");
    EXPECT_EQ(window.capacity(), std::size_t{8});
}

TEST(Ruvia, io_buffer_compacts_without_replacing_storage_for_readable_self_append) {
    ruvia::http_io_buffer buffer;
    buffer.reserve(8);
    buffer.append("abcdefgh");
    const auto storage = reinterpret_cast<std::uintptr_t>(buffer.data());
    buffer.consume(5);

    buffer.append(buffer.view().substr(1));

    EXPECT_EQ(buffer.view(), "fghgh");
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(buffer.data()), storage);
}

TEST(Ruvia, io_buffer_small_reads_preserve_the_sliding_window) {
    for (const bool prepared : {false, true}) {
        {
            ruvia::http_io_buffer buffer;
            std::string expected(64, '\0');
            for (std::size_t index = 0; index < expected.size(); ++index) {
                expected[index] = static_cast<char>(index);
            }
            buffer.append(expected);
            for (std::size_t index = 0; index < 1024; ++index) {
                buffer.consume(1);
                expected.erase(0, 1);
                const char byte = static_cast<char>(index);
                if (prepared) {
                    buffer.prepare(1)[0] = byte;
                    buffer.commit(1);
                } else {
                    buffer.append(std::string_view(&byte, 1));
                }
                expected.push_back(byte);
                EXPECT_EQ(buffer.view(), std::string_view(expected));
            }
            // A self-append can grow or compact; it must read the old window.
            buffer.consume(32);
            expected.erase(0, 32);
            const auto copied = expected;
            buffer.append(buffer.view());
            expected.append(copied);
            EXPECT_EQ(buffer.view(), std::string_view(expected));
        }
    }
}

TEST(Ruvia, io_buffer_move_assignment_transfers_storage_and_readable_window) {
    static_assert(std::is_nothrow_move_assignable_v<ruvia::http_io_buffer>);
    ruvia::http_io_buffer source;
    source.reserve(128);
    source.append("prefix-payload");
    source.consume(7);
    const auto* const data = source.data();
    const auto capacity = source.capacity();
    ruvia::http_io_buffer target;
    target.append(std::string(8192, 'x'));
    EXPECT_EQ(&(target = std::move(source)), &target);
    EXPECT_EQ(target.data(), data);
    EXPECT_EQ(target.capacity(), capacity);
    EXPECT_EQ(target.view(), "payload");
    EXPECT_TRUE(source.empty());
    EXPECT_EQ(source.capacity(), std::size_t{0});
    source.append("reused");
    EXPECT_EQ(source.view(), "reused");
    auto& self = target;
    target = std::move(self);
    EXPECT_EQ(target.data(), data);
    EXPECT_EQ(target.view(), "payload");
    ruvia::http_io_buffer empty;
    target = std::move(empty);
    EXPECT_TRUE(target.empty());
    EXPECT_EQ(target.capacity(), std::size_t{0});
    target.append("after-empty");
    EXPECT_EQ(target.view(), "after-empty");
    source = std::move(target);
    EXPECT_EQ(source.view(), "after-empty");
    EXPECT_TRUE(target.empty());
    EXPECT_EQ(target.capacity(), std::size_t{0});
}
