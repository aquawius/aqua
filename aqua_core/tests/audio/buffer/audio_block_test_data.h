#ifndef AQUA_TESTS_AUDIO_BUFFER_AUDIO_BLOCK_TEST_DATA_H
#define AQUA_TESTS_AUDIO_BUFFER_AUDIO_BLOCK_TEST_DATA_H

// AudioBlockRing / StreamPacketizer 测试共享的 PCM 帧构造 helper。

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

constexpr std::uint32_t kBytesPerFrame = 8; // 立体声 f32

// 每帧内容 = 帧序号（放在前两字节），便于断言"读到的是哪一帧"。
std::vector<std::byte> make_frames(std::uint64_t first, std::uint32_t count)
{
    std::vector<std::byte> out(static_cast<std::size_t>(count) * kBytesPerFrame);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto value = static_cast<std::uint16_t>(first + i);
        out[i * kBytesPerFrame] = static_cast<std::byte>(value & 0xFF);
        out[i * kBytesPerFrame + 1] = static_cast<std::byte>(value >> 8);
    }
    return out;
}

std::uint16_t frame_id(const std::vector<std::byte>& buffer, std::size_t index)
{
    const auto offset = index * kBytesPerFrame;
    return static_cast<std::uint16_t>(
        std::to_integer<std::uint8_t>(buffer[offset])
        | (std::to_integer<std::uint8_t>(buffer[offset + 1]) << 8));
}

} // namespace

#endif // AQUA_TESTS_AUDIO_BUFFER_AUDIO_BLOCK_TEST_DATA_H
