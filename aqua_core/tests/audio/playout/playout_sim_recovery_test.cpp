#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace aqua::sim {
namespace {

    constexpr std::uint64_t kSampleRate = 48'000;

    [[nodiscard]] std::uint64_t silence_in_second(const SimRun& run, std::size_t second)
    {
        // Per-second snapshots are taken immediately before each whole-second
        // boundary, so their cumulative-counter delta describes [second, second+1).
        return run.at_sec(second + 1).silence_frames - run.at_sec(second).silence_frames;
    }

    void expect_audio_resumed(const SimRun& run, std::size_t clean_start_sec,
        std::size_t clean_end_sec, const char* label)
    {
        ASSERT_GT(clean_end_sec, clean_start_sec + 5);

        // A clean network should bring the pipeline out of complete silence
        // promptly. Allow one startup/re-prefill second, then reject any further
        // full-silence second during this recovery window.
        bool resumed_by_second_two = false;
        for (std::size_t sec = clean_start_sec; sec < clean_start_sec + 2; ++sec) {
            if (silence_in_second(run, sec) < kSampleRate) {
                resumed_by_second_two = true;
            }
        }
        EXPECT_TRUE(resumed_by_second_two) << label << ": no audible output within 2s of clean link";

        for (std::size_t sec = clean_start_sec + 2; sec < clean_start_sec + 6; ++sec) {
            EXPECT_LT(silence_in_second(run, sec), kSampleRate)
                << label << ": full-silence second at t=" << sec << "s after run start";
        }

        for (std::size_t sec = clean_start_sec + 3; sec <= clean_end_sec; ++sec) {
            EXPECT_GE(run.at_sec(sec).playhead_media, run.at_sec(sec - 1).playhead_media)
                << label << ": media playhead moved backwards at t=" << sec << "s";
        }

        const auto& before_tail = run.at_sec(clean_end_sec - 5);
        const auto& end = run.at_sec(clean_end_sec);
        EXPECT_GT(end.playhead_media, before_tail.playhead_media + 3 * kSampleRate)
            << label << ": playback media clock stopped during clean tail";
        EXPECT_TRUE(end.state == audio::PlayoutState::Content
            || end.state == audio::PlayoutState::Conceal)
            << label << ": playback did not return to content state";

        std::uint64_t tail_silence = 0;
        for (std::size_t sec = clean_end_sec - 5; sec < clean_end_sec; ++sec) {
            tail_silence += silence_in_second(run, sec);
        }
        EXPECT_LT(tail_silence, kSampleRate / 10)
            << label << ": clean tail still contains more than 100ms of inserted silence";
    }

} // namespace

TEST(PlayoutSimRecovery, FullOutageWeakReturnThenCleanLinkResumes)
{
    constexpr std::size_t kWarmupSec = 20;
    constexpr std::size_t kOutageSec = 3;
    constexpr std::size_t kWeakLossSec = 4;
    constexpr std::size_t kJitterSec = 4;
    constexpr std::size_t kCleanStartSec
        = kWarmupSec + kOutageSec + kWeakLossSec + kJitterSec;
    constexpr std::size_t kRecoverySec = 35;
    constexpr std::size_t kEndSec = kCleanStartSec + kRecoverySec;

    auto cfg = wifi_recovery_scenario(kWarmupSec, kOutageSec, kWeakLossSec,
        kJitterSec, kRecoverySec);
    cfg.loss_events_from_loss_gap = true; // production loss-accounting wiring
    const auto run = ClosedLoopHarness(std::move(cfg)).run();

    ASSERT_EQ(run.per_second.size(), kEndSec);
    EXPECT_GT(silence_in_second(run, kWarmupSec + 1), kSampleRate / 2)
        << "complete outage should produce a substantial silence interval";
    EXPECT_GT(run.packets_lost, 0u);
    EXPECT_GT(run.packets_delivered, 0u);
    EXPECT_LT(run.packets_delivered, run.packets_sent)
        << "outage and weak-link phases must actually impair delivery";

    expect_audio_resumed(run, kCleanStartSec, kEndSec, "weak-link recovery");

    EXPECT_LE(run.final.cur_slots, run.at_sec(kCleanStartSec + 15).cur_slots)
        << "buffer target should be falling during the long clean recovery tail";

    // Once the delayed transition packets have drained, the clean tail must not
    // keep generating late/out-of-window rejects or repeated recovery anchors.
    const auto& settled = run.at_sec(kCleanStartSec + 5);
    EXPECT_EQ(run.final.late_rejects, settled.late_rejects);
    EXPECT_EQ(run.final.oow_rejects, settled.oow_rejects);
    EXPECT_EQ(run.final.reanchors, settled.reanchors);
}

TEST(PlayoutSimRecovery, RepeatedOutagesRecoverIndependently)
{
    constexpr std::size_t kWarmupSec = 15;
    constexpr std::size_t kOutageSec = 2;
    constexpr std::size_t kBetweenSec = 10;
    constexpr std::size_t kFinalRecoverySec = 25;
    constexpr std::size_t kFirstReturnSec = kWarmupSec + kOutageSec;
    constexpr std::size_t kSecondOutageSec = kFirstReturnSec + kBetweenSec;
    constexpr std::size_t kSecondReturnSec = kSecondOutageSec + kOutageSec;
    constexpr std::size_t kEndSec = kSecondReturnSec + kFinalRecoverySec;

    auto cfg = repeated_outage_recovery_scenario(kWarmupSec, kOutageSec,
        kBetweenSec, kFinalRecoverySec);
    cfg.loss_events_from_loss_gap = true;
    const auto run = ClosedLoopHarness(std::move(cfg)).run();

    ASSERT_EQ(run.per_second.size(), kEndSec);
    expect_audio_resumed(run, kFirstReturnSec, kSecondOutageSec, "first outage recovery");
    expect_audio_resumed(run, kSecondReturnSec, kEndSec, "second outage recovery");
}

TEST(PlayoutSimRecovery, DelayedUdpFlushCannotKeepPlaybackStarved)
{
    constexpr std::size_t kCleanStartSec = 18; // queue phase ends at t=17.5s
    constexpr std::size_t kEndSec = 39;

    auto cfg = wifi_delayed_flush_scenario(15.0, 2.0, 0.5, 180.0, 21.5);
    cfg.loss_events_from_loss_gap = true;
    const auto run = ClosedLoopHarness(std::move(cfg)).run();

    ASSERT_EQ(run.per_second.size(), kEndSec);
    EXPECT_GT(run.packets_lost, 0u) << "the full outage must drop packets";
    EXPECT_GT(run.final.late_rejects + run.final.oow_rejects, 0u)
        << "delayed pre-recovery packets should be recognized as stale";
    expect_audio_resumed(run, kCleanStartSec, kEndSec, "delayed UDP flush");

    const auto& drained = run.at_sec(kCleanStartSec + 3);
    EXPECT_EQ(run.final.late_rejects, drained.late_rejects);
    EXPECT_EQ(run.final.oow_rejects, drained.oow_rejects);
    EXPECT_EQ(run.final.reanchors, drained.reanchors)
        << "old queued packets must not repeatedly re-anchor playback";
}

} // namespace aqua::sim
