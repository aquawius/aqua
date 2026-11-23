#include "ui_demo.h"

#include "log_buffer.h"

#include <imgui.h>

#include <cmath>

namespace aqua::gui {

void seed_demo_logs()
{
    // 演示日志刻意写成英文、并模仿 core 的行文——面板里显示的是"与终端一致的
    // spdlog 输出"，中文日志会立刻露出"这是假的"（用户 2026-10-18 指出）。
    LogBuffer& log = log_buffer();
    log.append(kLogInfo, "aqua_client_gui: demo mode, no real connection (metrics are synthetic)");
    log.append(kLogInfo, "audio device enumeration complete, following system default");
    log.append(kLogInfo, "demo session 0x0000A3F1: 48000 Hz / 2ch / F32LE, 175 frames per packet");
    log.append(kLogDebug, "playout: capacity=110ms, adaptive target on, startup_target=26ms");
    log.append(kLogWarn, "arrival jitter 3.2 ms exceeds soft band, target raised to 30.0 ms");
    log.append(kLogInfo, "playback started (shared mode), buffer primed");
}

void fill_demo_tiles_at(double t, double (&v)[6])
{
    v[0] = 0.42 + 0.05 * std::sin(t * 0.7);
    v[1] = 26.0 + 2.0 * std::sin(t * 0.5);
    v[2] = 26.0 + 2.0 * std::sin(t * 0.5 + 0.4);
    v[3] = 3.2 + 0.6 * std::sin(t * 1.1);
    v[4] = 0.01;
    v[5] = 0.0;
}

void fill_demo_tiles(double (&v)[6])
{
    fill_demo_tiles_at(ImGui::GetTime(), v);
}

void fill_demo_link(double (&v)[kDemoLinkCount])
{
    // 与真实会话的量级对齐（175 帧/包 @48kHz ≈ 3.6 ms 一包 ≈ 278 包/秒）：
    // 演示模式整屏都是拟真数据，数字之间也必须自洽，否则一眼假。
    const double t = ImGui::GetTime();
    // 占用槽与水位同源（tiles[0] × 容量）：面板上「缓冲水位 42%」和「占用 5/11 槽」
    // 是同一件事的两种写法，两边各写一套公式迟早对不上（此前就是 42% vs 9/30）。
    // 容量 11 槽 × 10 ms 包 = 110 ms，与演示日志里的 capacity=110ms 一致。
    double tiles[6];
    fill_demo_tiles_at(t, tiles);
    v[0] = std::round(tiles[0] * 11.0);               // 占用槽
    v[1] = 11.0;                                      // 容量槽
    v[2] = 278.0 + 6.0 * std::sin(t * 0.9);           // 到达包速
    v[3] = 12.0 + 3.0 * std::sin(t * 1.7);            // ACK 延迟 ms
    v[4] = 0.0;                                       // 乱序
    v[5] = 0.0;                                       // 迟到
    v[6] = 0.0;                                       // 重锚
    v[7] = 0.0;                                       // 掩盖
    v[8] = 7.0;                                       // 目标下限槽
    v[9] = 20.0;                                      // 目标上限槽
}

DemoFormat demo_format()
{
    // 数字之间必须自洽：48 kHz × 2ch × F32(4B) = 3072 kbps；480 帧 @48k = 10.0 ms。
    // （此前写的 1536 kbps 是 16-bit 的量级，和同一行的 "PCM F32LE / 32 bit"
    // 对不上——演示模式整屏都是拟真数据，这种矛盾一眼就露馅。）
    return DemoFormat {
        "48 kHz · 立体声 · PCM F32LE · 3072 kbps · 480 帧 ≈ 10.0 ms",
        "PCM F32LE",
        48000,
        2,
        32,
        3072,
        480,
        10.0,
    };
}

} // namespace aqua::gui
