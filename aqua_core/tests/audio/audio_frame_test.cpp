// AudioFrame 的良构校验契约：frame_count 必须与 data 长度匹配。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/audio_frame.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <span>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;

AudioFormat make_valid_format()
{
    return AudioFormat {
        AudioEncoding::PCM_F32LE,
        2,
        48000,
    };
}

TEST(AudioFrameTest, WellFormedFrame)
{
    const auto fmt = make_valid_format();
    std::byte storage[1152] { };
    AudioFrame frame {
        1, // 序列号
        144, // 帧数
        std::span<const std::byte>(storage),
    };
    EXPECT_TRUE(frame.is_well_formed(fmt));
}

TEST(AudioFrameTest, MalformedFrameRejected)
{
    const auto fmt = make_valid_format();
    std::byte storage[1152] { };
    // frame_count 与 data 长度不匹配：143 frames 需要 1144 字节。
    AudioFrame bad_frame {
        2,
        143,
        std::span<const std::byte>(storage),
    };
    EXPECT_FALSE(bad_frame.is_well_formed(fmt));
}

} // namespace
