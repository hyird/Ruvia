#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/http_io_buffer.h"

TEST(Ruvia, io_buffer_prepare_commit_capacity_prediction_and_growth) {
    ruvia::http_io_buffer buf;
    auto space = buf.prepare(16);
    EXPECT_TRUE(space.size() == 16U && buf.empty());
    std::memcpy(space.data(), "hello", 5);
    buf.commit(5);
    EXPECT_TRUE(buf.view() == "hello" && buf.capacity() >= 16U);
    EXPECT_THROW(buf.commit(buf.capacity()), std::exception);
    EXPECT_EQ(buf.view(), "hello");

    const std::string large(100, 'x');
    buf.prepare(1)[0] = '!';
    buf.commit(1);
    buf.append(large);
    EXPECT_EQ(buf.view(), "hello!" + large);
    EXPECT_THROW((void)buf.prepare(static_cast<std::size_t>(-1)), std::length_error);
    EXPECT_EQ(buf.view(), "hello!" + large);

    ruvia::http_io_buffer pred;
    pred.reserve(8);
    pred.append("abcdef");
    pred.consume(4);
    const auto readable = pred.view();
    EXPECT_TRUE(pred.capacity_after_write(0) == 8U && pred.capacity_after_write(3) == 8U && pred.view().data() == readable.data() && pred.view() == "ef");
    std::memcpy(pred.prepare(3).data(), "ghi", 3);
    pred.commit(3);
    const auto grown = pred.capacity_after_write(4);
    EXPECT_TRUE(pred.capacity() == 8U && grown >= 9U);
    pred.append("jklm");
    EXPECT_TRUE(pred.capacity() == grown && pred.view() == "efghijklm");
    EXPECT_THROW((void)pred.capacity_after_write(static_cast<std::size_t>(-1)), std::length_error);
    EXPECT_TRUE(pred.capacity() == grown && pred.view() == "efghijklm");
}

TEST(Ruvia, io_buffer_self_append_and_sliding_window) {
    ruvia::http_io_buffer buf, win, compact;
    buf.reserve(8);
    buf.append("abcdef");
    buf.append(buf.view().substr(0, 2));  // Fits tail.
    EXPECT_EQ(buf.view(), "abcdefab");
    buf.append(buf.view());  // Reallocates while reading old storage.
    EXPECT_EQ(buf.view(), "abcdefababcdefab");

    // Source inside consumed prefix reuses freed prefix without reallocating.
    win.reserve(8);
    win.append("abcdefgh");
    const auto consumed = win.view();
    win.consume(6);
    win.append(consumed.substr(0, 4));
    EXPECT_TRUE(win.view() == "ghabcd" && win.capacity() == 8U);

    // Readable self-append compacts in place at identical storage address.
    compact.reserve(8);
    compact.append("abcdefgh");
    const auto storage = reinterpret_cast<std::uintptr_t>(compact.data());
    compact.consume(5);
    compact.append(compact.view().substr(1));
    EXPECT_TRUE(compact.view() == "fghgh" && reinterpret_cast<std::uintptr_t>(compact.data()) == storage);

    for (const bool prepared : {false, true}) {
        ruvia::http_io_buffer slide;
        std::string expected(64, '\0');
        for (std::size_t i = 0; i < expected.size(); ++i) {
            expected[i] = static_cast<char>(i);
        }
        slide.append(expected);
        for (std::size_t i = 0; i < 1024; ++i) {
            slide.consume(1);
            expected.erase(0, 1);
            const char byte = static_cast<char>(i);
            if (prepared) {
                slide.prepare(1)[0] = byte;
                slide.commit(1);
            } else {
                slide.append(std::string_view(&byte, 1));
            }
            expected.push_back(byte);
            EXPECT_EQ(slide.view(), std::string_view(expected));
        }
        slide.consume(32);
        expected.erase(0, 32);
        const auto copied = expected;
        slide.append(slide.view());
        expected.append(copied);
        EXPECT_EQ(slide.view(), std::string_view(expected));
    }
}

TEST(Ruvia, io_buffer_move_assignment_transfers_storage_and_readable_window) {
    static_assert(std::is_nothrow_move_assignable_v<ruvia::http_io_buffer>);
    ruvia::http_io_buffer src, dst, empty;
    src.reserve(128);
    src.append("prefix-payload");
    src.consume(7);
    const auto* const data = src.data();
    const auto cap = src.capacity();

    dst.append(std::string(8192, 'x'));
    EXPECT_EQ(&(dst = std::move(src)), &dst);
    EXPECT_TRUE(dst.data() == data && dst.capacity() == cap && dst.view() == "payload" && src.empty() && src.capacity() == 0U);
    src.append("reused");
    EXPECT_EQ(src.view(), "reused");

    auto& self = dst;
    dst = std::move(self);
    EXPECT_TRUE(dst.data() == data && dst.view() == "payload");

    dst = std::move(empty);
    EXPECT_TRUE(dst.empty() && dst.capacity() == 0U);
    dst.append("after-empty");
    EXPECT_EQ(dst.view(), "after-empty");
}
