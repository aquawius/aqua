#ifndef AQUA_APP_GUI_SERVER_UI_SERVER_INTERNAL_H
#define AQUA_APP_GUI_SERVER_UI_SERVER_INTERNAL_H

// ui_server_*.cpp 之间真正需要共享的助手；公开入口仍只由 ui_server.h 声明。
#include "ui_server.h"

#include <aqua/audio/audio_format.h>
#include <aqua/runtime/runtime_state.h>

#include <cstdint>
#include <string>

namespace aqua::gui::server_ui_detail {

std::string fmt_text(const char* fmt, ...);

struct EncodingChoice {
    aqua::audio::AudioEncoding encoding;
    const char* name;
};

// 顺序即下拉框顺序；默认下标 2 = PCM F32LE（core 的默认编码）。
constexpr EncodingChoice kEncodings[] = {
    { aqua::audio::AudioEncoding::PCM_S16LE, "PCM S16LE" },
    { aqua::audio::AudioEncoding::PCM_S32LE, "PCM S32LE" },
    { aqua::audio::AudioEncoding::PCM_F32LE, "PCM F32LE" },
    { aqua::audio::AudioEncoding::PCM_S24LE, "PCM S24LE" },
    { aqua::audio::AudioEncoding::PCM_U8, "PCM U8" },
};
constexpr int kEncodingCount
    = static_cast<int>(sizeof(kEncodings) / sizeof(kEncodings[0]));

// Opus 的产品档位（与 core 的 is_product_opus_packet_duration_ms 同一条菜单）。
// GUI 用下拉框而不是自由输入：菜单外的值在核心里本来就会被拒绝。
constexpr double kOpusPacketMsMenu[] = { 2.5, 5.0, 10.0, 20.0 };
constexpr int kOpusPacketMsCount
    = static_cast<int>(sizeof(kOpusPacketMsMenu) / sizeof(kOpusPacketMsMenu[0]));
// 与 Android 客户端同一组 Opus 码率档位；服务端默认值不能是"自动"，必须给客户端
// 一个确定的码率。
constexpr std::uint32_t kOpusBitrateMenu[] = { 32, 64, 80, 96, 128, 160, 192, 256, 320 };
constexpr int kOpusBitrateCount
    = static_cast<int>(sizeof(kOpusBitrateMenu) / sizeof(kOpusBitrateMenu[0]));

constexpr const char* kCaptureSources[] = { "系统输出（loopback）", "输入设备（麦克风）" };
constexpr int kCaptureSourceCount = 2;

// 设备下拉第一项：跟随系统默认（与 client 的「系统默认（跟随）」同名）。
constexpr const char* kFollowSystemLabel = "系统默认（跟随）";

int encoding_index_of(aqua::audio::AudioEncoding encoding);
const char* encoding_name_of(aqua::audio::AudioEncoding encoding);

bool build_config_from_form(ServerUiState& s, aqua::runtime::ServerRuntimeConfig& out);

void draw_config_card(ServerUiState& s);
void draw_runtime_card(ServerUiState& s);
void draw_sessions(const ServerUiState& s);
void draw_stats_tab(ServerUiState& s);
void draw_settings_window(ServerUiState& s);

} // namespace aqua::gui::server_ui_detail

#endif // AQUA_APP_GUI_SERVER_UI_SERVER_INTERNAL_H
