#ifndef AQUA_APP_GUI_SERVER_UI_SERVER_INTERNAL_H
#define AQUA_APP_GUI_SERVER_UI_SERVER_INTERNAL_H

// ui_server_*.cpp 之间真正需要共享的助手；公开入口仍只由 ui_server.h 声明。
#include "ui_server.h"
#include "ui_format.h"

#include <aqua/audio/audio_format.h>
#include <aqua/config/audio_config.h>
#include <aqua/runtime/runtime_state.h>

#include <cstdint>
#include <string>

namespace aqua::gui::server_ui_detail {



// 编码下拉顺序表：唯一定义在 common/ui_format（kEncodingChoices，顺序即下拉
// 顺序；默认下标 2 = PCM F32LE，core 的默认编码）。这里只保留 server_ui_detail
// 的旧名字，调用点不用改——此前本文件、client_session、ui_metrics 各有一份
// 逐字相同的表，兜底值还分 "—" 和 "-"。
using EncodingChoice = aqua::gui::EncodingChoice;
inline constexpr const EncodingChoice* kEncodings = aqua::gui::kEncodingChoices;
inline constexpr int kEncodingCount = aqua::gui::kEncodingChoiceCount;

// Opus 的产品档位（与 core 的 is_product_opus_packet_duration_ms 同一条菜单）。
// GUI 用下拉框而不是自由输入：菜单外的值在核心里本来就会被拒绝。
constexpr double kOpusPacketMsMenu[] = { 2.5, 5.0, 10.0, 20.0 };
constexpr int kOpusPacketMsCount
    = static_cast<int>(sizeof(kOpusPacketMsMenu) / sizeof(kOpusPacketMsMenu[0]));
// Opus 码率档位：唯一定义在 config/audio_config.h（OPUS_BITRATE_MENU）。
// 服务端默认值不能是"自动"，必须给客户端一个确定的码率——所以这里没有 0。
// 引用而非指针：std::begin/end 与 range-for 才能作用在数组上。
inline constexpr const auto& kOpusBitrateMenu = aqua::config::OPUS_BITRATE_MENU;
inline constexpr int kOpusBitrateCount = aqua::config::OPUS_BITRATE_MENU_COUNT;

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
