#include "app_frame_loop.h"

#include <imgui_impl_sdl3.h>

#include <algorithm>

namespace aqua::gui {

void pace_frame(Uint64 frame_start_ns, Uint64& last_input_ms,
    int frame_rate_mode, SDL_Window* window, bool& done)
{
    int target_fps = 0;
    switch (frame_rate_mode) {
    case 1:
        target_fps = 60;
        break;
    case 2:
        target_fps = 30;
        break;
    case 3:
        target_fps = 15;
        break;
    case 4:
        target_fps = 0;
        break;
    case 0:
    default:
        target_fps = (SDL_GetTicks() - last_input_ms < 1500) ? 60 : 15;
        break;
    }
    if (target_fps <= 0) {
        return;
    }
    // 自适应档且本帧判为"静止"：鼠标一动就缩短这一帧的等待（否则第一下移动
    // 还要等满 66 ms 才看到 hover 反馈），但不会因此突破 60 fps。
    const bool adaptive_idle = (frame_rate_mode == 0 && target_fps == 15);
    const Uint64 budget_ns = 1000000000ull / static_cast<Uint64>(target_fps);
    Uint64 deadline_ns = frame_start_ns + budget_ns;
    while (!done) {
        const Uint64 now_ns = SDL_GetTicksNS();
        if (now_ns >= deadline_ns) {
            break;
        }
        const Uint64 left_ms = (deadline_ns - now_ns) / 1000000ull;
        SDL_Delay(static_cast<Uint32>(std::clamp<Uint64>(left_ms, 1u, 4u)));
        SDL_Event e;
        bool any = false;
        bool urgent = false;
        bool motion = false;
        while (SDL_PollEvent(&e)) {
            any = true;
            ImGui_ImplSDL3_ProcessEvent(&e);
            switch (e.type) {
            case SDL_EVENT_MOUSE_MOTION:
                motion = true;
                // 按住拖动（滑条 / 选文字 / 拖窗口）必须跟手。
                urgent = urgent || (e.motion.state != 0);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
            case SDL_EVENT_MOUSE_WHEEL:
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
            case SDL_EVENT_TEXT_INPUT:
                urgent = true;
                break;
            default:
                if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST) {
                    urgent = true; // 改变大小 / 曝光 / 失焦：要立即重画
                }
                break;
            }
            if (e.type == SDL_EVENT_QUIT) {
                done = true;
            }
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED
                && e.window.windowID == SDL_GetWindowID(window)) {
                done = true;
            }
        }
        if (any) {
            last_input_ms = SDL_GetTicks();
            if (adaptive_idle && motion) {
                deadline_ns = std::min<Uint64>(deadline_ns, SDL_GetTicksNS() + 16000000ull);
            }
            if (urgent) {
                break; // 急事：立刻出下一帧
            }
        }
    }
}

void fps_tick(Uint64& window_start_ns, int& window_frames, float& out_fps)
{
    ++window_frames;
    const Uint64 now_ns = SDL_GetTicksNS();
    const Uint64 span_ns = now_ns - window_start_ns;
    if (span_ns >= 500000000ull) {
        out_fps = static_cast<float>(
            static_cast<double>(window_frames) * 1.0e9 / static_cast<double>(span_ns));
        window_start_ns = now_ns;
        window_frames = 0;
    }
}

} // namespace aqua::gui
