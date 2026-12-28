// RT 零分配守卫：StorePlaybackStage::pull 是播放回调的热路径
// （PlayOutController::pull -> decode/conceal/fill/splice/rate），
// 正常路径不得发生堆分配。测试用线程局部 operator new 计数，只包住 pull 调用。

#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/playout_store_stage.h"
#include "aqua/audio/playback/playout/rate_actuator.h"

#include "support/allocation_guard.h"

#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::RateActuatorConfig;
using aqua::audio::StorePlaybackConfig;
using aqua::audio::StorePlaybackStage;

constexpr std::uint32_t kFrameCount = 175;
constexpr std::uint32_t kFrameBytes = 4; // mono PCM_F32LE
constexpr std::uint32_t kCapacity = 64;

std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((seq * 17 + i) & 0xFF);
    }
    return data;
}

void feed(PlayoutController& controller, std::uint64_t first, std::uint64_t count)
{
    for (std::uint64_t seq = first; seq < first + count; ++seq) {
        const auto payload = payload_for(seq);
        (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, seq * 3'645'833ull);
    }
}

StorePlaybackConfig config_for(bool rate_control, std::uint32_t max_frames)
{
    StorePlaybackConfig config;
    config.frame_bytes = kFrameBytes;
    config.channels = 1;
    config.encoding = AudioEncoding::PCM_F32LE;
    config.packet_ms = static_cast<double>(kFrameCount) * 1000.0 / 48000.0;
    config.rate_control = rate_control;
    config.actuator = RateActuatorConfig { };
    config.max_frames = max_frames;
    return config;
}

} // namespace

TEST(RtAllocationGuardTest, StorePlaybackStagePullDoesNotAllocate)
{
    for (const bool rate_control : { false, true }) {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 6 * 3.6458333333333335;
        auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
            std::byte { 0 }, policy);
        ASSERT_TRUE(created.has_value());
        feed(**created, 0, 16);

        StorePlaybackStage stage;
        ASSERT_TRUE(stage.configure(**created, config_for(rate_control, 512)));
        std::vector<std::byte> out(512 * kFrameBytes);

        // Debug presets 打开 RT/Target 调试日志（设计上允许破坏 RT 契约）；
        // 测量期间临时关闭默认 logger，验证正常路径本身的零分配。
        auto* logger = spdlog::default_logger_raw();
        const auto previous_level = logger ? logger->level() : spdlog::level::info;
        if (logger) {
            logger->set_level(spdlog::level::off);
        }
        aqua::test::ScopedAllocationCounter counter;
        for (int i = 0; i < 8; ++i) {
            (void)stage.pull(out, static_cast<std::uint64_t>(i) * 10'000'000ull);
        }
        const auto allocations = counter.stop();
        if (logger) {
            logger->set_level(previous_level);
        }
        EXPECT_EQ(allocations, 0u)
            << (rate_control ? "rate path allocated in StorePlaybackStage::pull"
                             : "passthrough path allocated in StorePlaybackStage::pull");
        EXPECT_EQ(stage.scratch_overflows(), 0u);
    }
}
