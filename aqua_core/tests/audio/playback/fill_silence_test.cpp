// 静音尾部填充的契约：纯函数，只填未写的尾部；写满/越界为 no-op。

#include "aqua/audio/playback/fill_silence.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>

namespace {

using aqua::audio::fill_silence_tail;

TEST(FillSilenceTest, OnlyTheUnwrittenTailIsFilled)
{
    std::array<std::byte, 8> output { };
    output.fill(std::byte { 0x5A });
    fill_silence_tail(output, 3, std::byte { 0x80 });
    EXPECT_EQ(output[2], std::byte { 0x5A }); // 已写部分不动
    for (std::size_t i = 3; i < output.size(); ++i) {
        EXPECT_EQ(output[i], std::byte { 0x80 });
    }

    // 写满 / 越界：no-op，不清掉真实音频。
    std::array<std::byte, 4> full { };
    full.fill(std::byte { 0x11 });
    fill_silence_tail(full, full.size(), std::byte { 0x00 });
    for (const auto b : full) {
        EXPECT_EQ(b, std::byte { 0x11 });
    }
    fill_silence_tail(full, full.size() + 10, std::byte { 0x00 });
    for (const auto b : full) {
        EXPECT_EQ(b, std::byte { 0x11 });
    }
}

} // namespace
