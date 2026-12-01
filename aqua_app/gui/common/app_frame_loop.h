#ifndef AQUA_APP_GUI_APP_FRAME_LOOP_H
#define AQUA_APP_GUI_APP_FRAME_LOOP_H

// 主循环骨架：帧率节流 / fps 滑窗 / 设置落盘 debounce——client 与 server
// 的 main.cpp 各写一份逐字相同的实现，合成这一份。
// 事件泵与截图落盘两端差异较大（client 有连接等待 / 预热计数），留在各自
// main.cpp。

#include <SDL3/SDL.h>

#include <cstdint>

namespace aqua::gui {

// 帧率节流：等到本帧预算耗尽，或"急"事件到达提前出帧。
//
// 目标帧率由 mode 决定：
//   0 = 自适应（有输入后 1.5s 内 60 fps、静止 15 fps）
//   1/2/3 = 固定 60 / 30 / 15；4 = 不限（返回，不等待）。
//
// 等待切成 ≤4 ms 的薄片，薄片里继续抽事件喂 ImGui，但只有"急"的事件才
// 提前出帧：
//   · 点击 / 按键 / 滚轮 / 窗口事件 / 按住拖动 → 立刻出帧（跟手）；
//   · 单纯移动鼠标 → 只续命"活跃窗口"（自适应档缩短本次等待到 16ms），
//     不打断等待——否则鼠标一动就 break，节流等于不存在。
// QUIT / 窗口关闭置 done。
void pace_frame(Uint64 frame_start_ns, Uint64& last_input_ms,
    int frame_rate_mode, SDL_Window* window, bool& done);

// 0.5 s 滑窗实测帧率（设置 → 外观显示"当前 N fps"）。
void fps_tick(Uint64& window_start_ns, int& window_frames, float& out_fps);

// 设置落盘 debounce：关框时立刻存一次；之后每 2s 检查一次（save 内部做
// 内容比较，未变化时 no-op）。保存失败时重新打开设置框（show_settings）。
template <typename State, typename SaveFn>
void settings_debounce_tick(State& s, bool& settings_open_last,
    Uint64& last_save_ns, SaveFn&& save)
{
    const Uint64 now_ns = SDL_GetTicksNS();
    if (settings_open_last && !s.show_settings) {
        if (!save(s)) {
            s.show_settings = true;
        }
        last_save_ns = now_ns;
    } else if (now_ns - last_save_ns >= 2000000000ull) {
        save(s);
        last_save_ns = now_ns;
    }
    settings_open_last = s.show_settings;
}

} // namespace aqua::gui

#endif // AQUA_APP_GUI_APP_FRAME_LOOP_H
