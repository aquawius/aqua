// 测试用的虚拟时钟：每次 pull 代表一个设备 callback 周期。
//
// 为什么需要它：墙钟冷却（reanchor_cooldown_ms）按 now_ns 的差计算。测试里传常量 1
// 时 Δ 永远是 0，第二次重锚会被永久压制——这不是实现的错，是测试没有时间。
//
// 起点 1e9 而不是 0：0 在 PlayoutController 里是"没有时间"的哨兵（旧调用点/未提供），
// 用它当起点会让"第一拍"被当成"未提供时间"。

#ifndef AQUA_TESTS_AUDIO_PLAYOUT_PLAYOUT_TEST_CLOCK_H
#define AQUA_TESTS_AUDIO_PLAYOUT_PLAYOUT_TEST_CLOCK_H

#include <cstdint>

namespace aqua::test {

struct PlayoutTestClock {
    static constexpr std::uint64_t kStartNs = 1'000'000'000;

    std::uint64_t now_ns = kStartNs;
    std::uint64_t step_ns = 10'000'000; // 默认 10 ms ≈ 一个常见 callback

    PlayoutTestClock() = default;

    // step = pull_frames × 1e9 / rate；pull_frames == 0 时退回 packet_frames。
    explicit PlayoutTestClock(std::uint64_t packet_frames, std::uint32_t rate,
        std::uint32_t pull_frames = 0) noexcept
    {
        const auto frames = pull_frames != 0 ? pull_frames : packet_frames;
        if (rate != 0) {
            step_ns = frames * 1'000'000'000ull / rate;
        }
    }

    [[nodiscard]] std::uint64_t tick() noexcept
    {
        now_ns += step_ns;
        return now_ns;
    }

    // 跳到 now + delta_ms（"停 200 ms 再恢复"这类用例）。
    [[nodiscard]] std::uint64_t tick_to(std::uint64_t delta_ms) noexcept
    {
        now_ns += delta_ms * 1'000'000ull;
        return now_ns;
    }
};

} // namespace aqua::test

#endif // AQUA_TESTS_AUDIO_PLAYOUT_PLAYOUT_TEST_CLOCK_H
