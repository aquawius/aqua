#include "ui_panels.h"

#include "app_style.h"
#include "app_settings.h"
#include "playout_presets.h"
#include "log_buffer.h"
#include "ui_layout.h"
#include "ui_state.h"
#include "ui_strings.h"

#include <aqua/config/playout_config.h>
#include <aqua_app/cli/cli_version.h>

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <iterator>

namespace aqua::gui {
namespace {

// 设置框的标题（OpenPopup / BeginPopupModal 必须同名）。
constexpr const char* kSettingsTitle = "设置";

// ---- 设置 → 外观 ----
// 主题 / 密度 / 圆角 / 字体 / 运行日志。全部即时生效（ImGui 1.92 惰性烘焙）。
// 连接行为（自动重连）不在这一页——那是"设置 → 连接"的事。
void draw_appearance_tab(UiState& s)
{
    const auto text = [](UiStringId id) { return ui_text(id).data(); };
    ImGui::SeparatorText(text(UiStringId::ThemeSection));
    const Theme themes[] = { Theme::Dark, Theme::Light, Theme::Classic };
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 24.0f);
        }
        if (ImGui::RadioButton(theme_name(themes[i]), s.theme == themes[i])) {
            s.theme = themes[i];
            apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        }
    }

    ImGui::SeparatorText(text(UiStringId::InterfaceSection));
    // 密度与圆角：即时生效、不持久化。密度只动留白，圆角动所有控件的角。
    const Density densities[] = { Density::Compact, Density::Normal, Density::Roomy };
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::Density));
    ImGui::SameLine(0.0f, 20.0f);
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 18.0f);
        }
        if (ImGui::RadioButton(density_name(densities[i]), s.density == densities[i])) {
            s.density = densities[i];
            apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        }
        // tooltip 挂在**每一项**上：放在循环外时 IsItemHovered 只指最后一个
        // RadioButton，前两项悬停没有任何说明。
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", text(UiStringId::DensityTooltip));
        }
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::Rounding));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    int rounding = static_cast<int>(std::lround(s.rounding));
    if (ImGui::SliderInt("##rounding", &rounding, 0, 10,
            rounding == 0 ? text(UiStringId::SquareCorner) : "%d px")) {
        s.rounding = static_cast<float>(rounding);
        apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::RoundingTooltipClient));
    }

    // 刷新率：main.cpp 的帧率节流直接读这个值（即时生效）。
    // 右端放实测帧率——"设置到底有没有生效"一眼可见，不用去猜。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::RefreshRate));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::BeginCombo("##frame_rate", kFrameRateModeNames[s.frame_rate_mode])) {
        for (int i = 0; i < kFrameRateModeCount; ++i) {
            const bool selected = (i == s.frame_rate_mode);
            if (ImGui::Selectable(kFrameRateModeNames[i], selected)) {
                s.frame_rate_mode = i;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::RefreshRateTooltipClient));
    }
    {
        char fps_text[32];
        std::snprintf(fps_text, sizeof(fps_text), "当前 %d fps",
            static_cast<int>(s.render_fps + 0.5f));
        same_line_right(ImGui::CalcTextSize(fps_text).x);
        ImGui::TextDisabled("%s", fps_text);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("最近 0.5 秒的实际渲染帧率（含静止降频）。");
        }
    }

    ImGui::SeparatorText(text(UiStringId::FontSection));
    // 1.92 滑条标签画在框右侧：标签独立 Text 放左，滑条空标签填充，
    // 档位值由 format 画在框内（与网络预设滑条同一套规避手法）。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::FontSize));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##font_size", &s.font_size, 12, 24, "%d px")) {
        // 拖动即改；main 循环每帧写 style.FontSizeBase，惰性烘焙即时生效。
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::FontSizeTooltip));
    }
    ImGui::TextDisabled("%s", text(UiStringId::FontSizeRange));

    ImGui::SeparatorText("运行日志");
    // GUI 不提供 Trace（kGuiMinLogLevel）；下标 = 级别 - 下限。
    static const char* const kLevelNames[] = { "Debug", "Info", "Warn", "Error" };
    if (s.log_min_level < kGuiMinLogLevel) {
        s.log_min_level = kGuiMinLogLevel;
    }
    if (s.log_min_level > kLogError) {
        s.log_min_level = kLogError;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("级别");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::BeginCombo("##set_log_level", kLevelNames[s.log_min_level - kGuiMinLogLevel])) {
        for (int i = kGuiMinLogLevel; i <= kLogError; ++i) {
            const bool selected = (i == s.log_min_level);
            if (ImGui::Selectable(kLevelNames[i - kGuiMinLogLevel], selected)) {
                s.log_min_level = i;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("设置 core 的最低记录级别，同时过滤运行日志面板。\n"
                          "Debug 信息更多，但日志刷新和文件占用也更高。");
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::Checkbox("自动滚动", &s.log_autoscroll);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("跟随尾部：有新日志且正停在底部时自动滚到底；\n"
                          "手动上滚会暂停跟随，回到底部即恢复。");
    }

    // 日志字号按用户 2026-10-18 要求从日志工具栏移到这里：日志是长期盯的东西，
    // 调好了不该在主界面常年占一个控件的位置。
    // 日志行数上限（用户 2026-10-19）：逐包 trace 或高频诊断时 2000 行几百毫秒就冲掉。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志行数");
    ImGui::SameLine();
    // 宽度与上面的「字体大小」保持一致（都是整行填充）：两个滑条相邻，宽度不同
    // 会显得像两种控件（用户 2026-10-19 反馈）。
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##log_capacity", &s.log_capacity,
        kLogCapacityMin, kLogCapacityMax, "%d 行");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("运行日志最多保留多少行（环形缓冲，旧的自动挤出）。\n"
                          "日志量大时（例如 Debug 级别）建议 ≥ 5000，否则很快被冲掉。\n"
                          "Ctrl + 点击滑条可以直接输入数值。");
    }
    ImGui::TextDisabled("200 – 10000 行，改动立即生效。");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志字号");
    ImGui::SameLine();
    // 宽度与上面的「字体大小」保持一致（都是整行填充）：两个滑条相邻，宽度不同
    // 会显得像两种控件（用户 2026-10-19 反馈）。
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##log_font_size", &s.log_font_size, 10, 20, "%d px");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("只作用于运行日志的输出框，与上面的 UI 字号相互独立。");
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志文件");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##log_file", "留空表示不写文件", s.log_file, sizeof(s.log_file));
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("与 CLI 的 --log-file 同义：启动时截断并持续写入这个文件。\n"
                          "路径改动于下次启动生效；留空表示只写控制台和运行日志面板。");
    }

    ImGui::SeparatorText("其他");
    if (ImGui::Button("恢复默认", ImVec2(120.0f, 0.0f))) {
        s.theme = Theme::Dark;
        s.density = Density::Normal;
        s.rounding = 5.0f;
        s.font_size = 16;
        s.log_min_level = kLogInfo;
        s.log_autoscroll = true;
        s.log_font_size = 14;
        s.log_capacity = kLogCapacityDefault;
        s.log_file[0] = '\0';
        s.frame_rate_mode = 0;
        apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        save_settings(s); // 重置也要落盘，否则下次启动又回到旧值
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("恢复外观与运行日志的默认值；不会修改连接、播放参数或当前会话。");
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("改动即时生效；关闭本窗口时自动保存。");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("保存在：\n%s", settings_path().c_str());
    }
}

// ---- 设置 → 连接 ----
// 只放"连接行为"：断线自动重连与重连间隔。地址 / 设备 / 网络预设仍在主界面
// 连接卡片上（那才是每次连接要确认的东西），这里不重复。
// 统计页只读 UiState，但设置框的 tab 表统一用 UiState& 签名，这里包一层。
void draw_stats_tab_editable(UiState& s)
{
    draw_stats_tab(s);
}

void draw_connection_tab(UiState& s)
{
    ImGui::SeparatorText("断线重连");
    ImGui::Checkbox("断线自动重连", &s.auto_reconnect);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("会话异常终止（网络中断 / 播放故障）后自动重建连接。\n"
                          "连接根本没建立起来（服务器不可达）时不重试。");
    }

    ImGui::BeginDisabled(!s.auto_reconnect);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("重连间隔");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200.0f);
    ImGui::SliderInt("##reconnect_delay", &s.reconnect_delay_s, 1, 10, "%d 秒");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("断线后等待的基础间隔；桌面端按次数指数退避，最长 15 秒。");
    }
    ImGui::EndDisabled();

    ImGui::TextDisabled("改动于下次连接生效；连接中不受影响。");

    ImGui::SeparatorText("当前连接参数");
    // 只读摘要：让用户在这一页能看到"我将用什么去连"，不用回主界面确认。
    // 键列定宽（值从同一个 x 起），与统计页的两列表同一套读法。
    const ImGuiStyle& st = ImGui::GetStyle();
    // 键列定宽 = 最长键实测（三行共用同一个 x，值列才成一条竖线）。
    const float key_w = std::max(ImGui::CalcTextSize("网络预设").x,
                                 ImGui::CalcTextSize("客户端名称").x)
        + st.ItemInnerSpacing.x * 2.0f;
    char endpoint[96];
    std::snprintf(endpoint, sizeof(endpoint), "%s:%s", s.server_ip, s.server_port);
    const char* const keys[3] = { "服务器", "客户端名称", "网络预设" };
    const char* const values[3] = {
        endpoint,
        s.client_name,
        s.custom_config ? "自定义预设参数" : playout_preset_label(s.preset_index),
    };
    for (int i = 0; i < 3; ++i) {
        ImGui::TextDisabled("%s", keys[i]);
        ImGui::SameLine(key_w);
        ImGui::TextUnformatted(values[i]);
    }
}

// ---- 设置 → 高级 ----
// 流请求 + 9 个显式毫秒播放参数 + 播放/容错开关。全部是连接属性：建连时固化，
// 连接中置灰，改动于下次连接生效。
void draw_advanced_tab(UiState& s)
{
    const PlayoutParamSpec (&specs)[kPlayoutParamCount] = playout_param_specs();
    const ImGuiStyle& st = ImGui::GetStyle();

    const bool locked = !s.demo
        && (s.phase == UiPhase::Connecting || s.phase == UiPhase::Reconnecting
            || s.phase == UiPhase::Connected);

    if (locked) {
        ImGui::BeginDisabled();
    }

    // ---- 流请求（CLI --request-codec / --request-packet-ms / --request-opus-kbps）----
    ImGui::SeparatorText("流请求");
    // 打包时长档位与 Android 的 PacketPreference 对齐：PCM 可用 2 ms；Opus（以及
    // "跟随服务端"这种可能协商到 Opus 的选择）只提供 2.5/5/10/20 ms。
    constexpr double kPacketMsOptions[] = { 0.0, 2.0, 2.5, 5.0, 10.0, 20.0 };
    constexpr const char* kPacketMsLabels[] = {
        "自动（跟随服务端）", "2 ms", "2.5 ms", "5 ms", "10 ms", "20 ms"
    };
    const auto packet_allowed = [&](std::size_t i) {
        return i == 0 || kPacketMsOptions[i] != 2.0 || s.request_codec_index == 1;
    };
    if (s.request_packet_ms == 2.0 && s.request_codec_index != 1) {
        s.request_packet_ms = 0.0; // 切到 Opus / 跟随服务端时回到自动
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("请求编码");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    constexpr const char* kRequestCodecs[] = {
        "跟随服务端（默认）", "PCM", "Opus"
    };
    if (ImGui::BeginCombo("##request_codec",
            kRequestCodecs[std::clamp(s.request_codec_index, 0, 2)])) {
        for (int i = 0; i < 3; ++i) {
            if (ImGui::Selectable(kRequestCodecs[i], s.request_codec_index == i)) {
                s.request_codec_index = i;
                if (s.request_packet_ms == 2.0 && i != 1) {
                    s.request_packet_ms = 0.0;
                }
            }
            if (s.request_codec_index == i) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("只是握手偏好：不指定时跟随服务端的默认编码；\n"
                          "服务端可能拒绝或协商另一种打包时长。实际值以会话信息为准。");
    }
    ImGui::TextDisabled("不指定时跟随服务端的默认编码；实际生效值见「统计 → 会话」。");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("请求打包时长");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(180.0f);
    const auto label_for_packet = [&]() -> const char* {
        for (std::size_t i = 0; i < std::size(kPacketMsOptions); ++i) {
            if (kPacketMsOptions[i] == s.request_packet_ms) {
                return kPacketMsLabels[i];
            }
        }
        return "自动（跟随服务端）"; // 旧设置里的自由值按自动处理
    };
    if (ImGui::BeginCombo("##request_packet_ms", label_for_packet())) {
        for (std::size_t i = 0; i < std::size(kPacketMsOptions); ++i) {
            if (!packet_allowed(i)) {
                continue;
            }
            if (ImGui::Selectable(kPacketMsLabels[i], kPacketMsOptions[i] == s.request_packet_ms)) {
                s.request_packet_ms = kPacketMsOptions[i];
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("自动：服务端按会话默认值下发。\n"
                          "PCM 可用 2 ms；Opus 只接受 2.5 / 5 / 10 / 20 ms。\n"
                          "服务端仍按 per-stream 能力裁决，实际值以会话信息为准。");
    }
    ImGui::TextDisabled("自动表示不指定，由服务器默认值决定；PCM 可选 2 ms，Opus 仅 2.5/5/10/20 ms。");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("请求 Opus 码率");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const bool opus_rate_meaningful = s.request_codec_index != 1;
    constexpr int kOpusKbpsMenu[] = { 0, 32, 64, 80, 96, 128, 160, 192, 256, 320 };
    char kbps_label[32];
    if (s.request_opus_kbps <= 0) {
        std::snprintf(kbps_label, sizeof(kbps_label), "%s", "自动");
    } else {
        std::snprintf(kbps_label, sizeof(kbps_label), "%d kbps", s.request_opus_kbps);
    }
    ImGui::BeginDisabled(!opus_rate_meaningful);
    if (ImGui::BeginCombo("##request_opus_kbps", kbps_label)) {
        for (int candidate : kOpusKbpsMenu) {
            const bool selected = s.request_opus_kbps == candidate;
            const char* item = candidate == 0 ? "自动" : nullptr;
            char item_buf[32];
            if (item == nullptr) {
                std::snprintf(item_buf, sizeof(item_buf), "%d kbps", candidate);
                item = item_buf;
            }
            if (ImGui::Selectable(item, selected)) {
                s.request_opus_kbps = candidate;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(opus_rate_meaningful
                ? "自动表示不指定，由服务端默认值决定；仅请求 Opus 时有意义。"
                : "请求编码为 PCM 时 Opus 码率不生效。");
    }
    ImGui::TextDisabled(opus_rate_meaningful ? "kbps（自动表示不指定，由服务器默认值决定）"
                                             : "PCM 请求下不生效");

    if (locked) {
        ImGui::EndDisabled();
    }

    // ---- 播放高级参数（9 个显式毫秒值）----
    ImGui::SeparatorText("高级参数");

    if (locked) {
        ImGui::BeginDisabled();
    }
    bool custom = s.custom_config;
    if (ImGui::Checkbox("自定义预设参数", &custom)) {
        set_custom_config(s, custom); // 开启那刻把当前档位的显式值抄进 playout_custom
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (locked) {
            ImGui::SetTooltip("连接中：播放参数已在建连时固定，断开后才能修改。");
        } else {
            ImGui::SetTooltip("开启后使用下方逐项设置的值；关闭后恢复当前网络预设的整组参数。\n"
                              "改动于下次连接生效。");
        }
    }
    if (locked) {
        ImGui::EndDisabled();
    }

    const float reset_w = ImGui::CalcTextSize("重置为档位值").x + st.FramePadding.x * 2.0f;
    same_line_right(reset_w);
    if (!s.custom_config || locked) {
        ImGui::BeginDisabled();
    }
    if (ImGui::Button("重置为档位值")) {
        s.playout_custom = playout_resolve(s.preset_index);
    }
    if (!s.custom_config || locked) {
        ImGui::EndDisabled();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (locked) {
            ImGui::SetTooltip("连接中：播放参数已在建连时固定，断开后才能修改。");
        } else if (!s.custom_config) {
            ImGui::SetTooltip("先勾选「自定义预设参数」，才能把逐项修改恢复为当前档位值。");
        } else {
            ImGui::SetTooltip("丢弃自定义修改，恢复当前网络预设的整组参数。");
        }
    }

    const PlayoutParams effective = s.custom_config
        ? playout_effective(s.playout_custom)
        : playout_resolve(s.preset_index);
    PlayoutParamRow rows[kPlayoutParamCount];
    if (s.custom_config) {
        for (int i = 0; i < kPlayoutParamCount; ++i) {
            rows[i] = PlayoutParamRow { specs[i].name, specs[i].unit, specs[i].desc,
                playout_param_get(effective, i) };
        }
        ImGui::TextDisabled("逐项微调中：所有值都会显式下发给 core，改动于下次连接生效。");
    } else {
        playout_param_rows(s.preset_index, rows);
        ImGui::TextDisabled("跟随主界面网络预设「%s」：勾选「自定义预设参数」后可逐项微调。",
            playout_preset_label(s.preset_index));
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    const bool editable = s.custom_config && !locked;
    float name_w = 0.0f;
    for (const PlayoutParamSpec& spec : specs) {
        name_w = std::max(name_w, ImGui::CalcTextSize(spec.name).x);
    }
    name_w += st.CellPadding.x;

    if (!editable) {
        ImGui::BeginDisabled();
    }
    if (ImGui::BeginTable("##playout_params", 2,
            ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
        ImGui::TableSetupColumn("param", ImGuiTableColumnFlags_WidthFixed, name_w);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        for (int i = 0; i < kPlayoutParamCount; ++i) {
            const PlayoutParamSpec& spec = specs[i];
            const PlayoutParamRow& row = rows[i];

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(spec.name);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s\n\n范围 %g – %g %s", spec.desc, spec.min, spec.max,
                    spec.unit);
            }

            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            char fmt[40];
            if (const char* mode = playout_param_mode_label(i, row.value); mode != nullptr) {
                std::snprintf(fmt, sizeof(fmt), "%s", mode);
            } else {
                std::snprintf(fmt, sizeof(fmt), spec.integer ? "%%d %s" : "%%g %s", spec.unit);
            }
            ImGui::PushID(i);
            if (spec.integer) {
                int v = static_cast<int>(std::llround(row.value));
                if (ImGui::SliderInt("##playout", &v, static_cast<int>(spec.min),
                        static_cast<int>(spec.max), fmt)) {
                    if (editable) {
                        playout_param_set(s.playout_custom, i, static_cast<double>(v));
                    }
                }
            } else {
                double v = row.value;
                if (ImGui::SliderScalar("##playout", ImGuiDataType_Double, &v,
                        &spec.min, &spec.max, fmt)) {
                    if (editable) {
                        playout_param_set(s.playout_custom, i, v);
                    }
                }
            }
            ImGui::PopID();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s\n\n范围 %g – %g %s%s",
                    spec.desc, spec.min, spec.max, spec.unit,
                    editable ? "" : "\n\n先勾选上面的「自定义预设参数」才能拖动");
            }
        }
        ImGui::EndTable();
    }
    if (!editable) {
        ImGui::EndDisabled();
    }

    // ---- 本地校验：与 core 同一条口径，尽量在连接前说清楚 ----
    {
        const double cap_ms = effective.capacity_ms;
        const double fixed_ms = effective.fixed_target_ms;
        const double floor_ms = effective.floor_target_ms;
        const double limit_ms = cap_ms - aqua::config::PLAYOUT_DEFAULT_TARGET_HEADROOM_MS;
        if (fixed_ms > 0.0 && floor_ms > 0.0) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("「固定目标」与「手工硬下限」互斥：固定模式不评估 floor，二者只能开一个。");
            ImGui::PopStyleColor();
        }
        if (fixed_ms > 0.0) {
            ImGui::TextDisabled("固定目标上限：容量 %g ms 减去 %g ms，得到 %g ms。", cap_ms,
                aqua::config::PLAYOUT_DEFAULT_TARGET_HEADROOM_MS, limit_ms);
            if (!(fixed_ms < limit_ms)) {
                ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
                ImGui::TextWrapped("固定目标 %g ms 必须严格小于 %g ms。", fixed_ms, limit_ms);
                ImGui::PopStyleColor();
            }
        }
        if (floor_ms > 0.0) {
            ImGui::TextDisabled("手工硬下限上限：容量 %g ms 减去 %g ms，得到 %g ms。", cap_ms,
                aqua::config::PLAYOUT_DEFAULT_TARGET_HEADROOM_MS, limit_ms);
            if (!(floor_ms < limit_ms)) {
                ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
                ImGui::TextWrapped("手工硬下限 %g ms 必须严格小于 %g ms。", floor_ms, limit_ms);
                ImGui::PopStyleColor();
            }
        }
        if (effective.event_eval_threshold_ms > 0.0
            && !(effective.event_eval_interval_ms > 0.0)) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("事件评估阈值 > 0 时，事件评估间隔必须 > 0。");
            ImGui::PopStyleColor();
        }
        ImGui::TextDisabled("容量按会话 ptime 换算槽，必须落在 4..1024 槽。");
    }

    // ---- 播放与容错 ----
    ImGui::SeparatorText("播放与容错");
    if (locked) {
        ImGui::BeginDisabled();
    }

    ImGui::Checkbox("速率控制", &s.playout_rate_control);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("开表示连续速率执行器修正播放时钟与媒体时钟的缓慢漂移（默认）。\n"
                          "关表示恒等路径，播放字节与存入字节完全一致（CLI 的 --disable-rate-control）。");
    }

    ImGui::Checkbox("掩盖", &s.playout_concealment);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("开表示缺帧时用真实历史 + 时间包络合成 PCM，Opus 走解码器 PLC（默认）。\n"
                          "关表示 PCM 与 Opus 掩盖都不执行，缺帧直接静音（--disable-concealment）。");
    }

    ImGui::Checkbox("拼接淡入淡出", &s.playout_splice);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("开表示 DROP / FILL / 掩盖进出做 1.33ms 交叉淡入淡出（默认）。\n"
                          "关表示整包硬拼接（--disable-splice）。");
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("回放缓冲");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputInt("##pb_frames", &s.playback_buffer_frames, 0, 0);
    s.playback_buffer_frames = std::clamp(s.playback_buffer_frames, 0, 8192);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("回放设备 I/O 粒度（采样帧；0 表示 设备允许的最小周期，默认）。\n"
                          "这是音频层缓冲，不是链路层的网络分包粒度。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("帧（0 表示 设备最小周期）");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("端点水位");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputDouble("##endpoint_padding", &s.endpoint_padding_periods, 0.1, 0.5, "%.2f");
    if (!std::isfinite(s.endpoint_padding_periods)) {
        s.endpoint_padding_periods = 1.5;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("WASAPI 端点缓冲水位（引擎周期倍数，默认 1.5）。\n"
                          "<=0 表示 灌满端点（旧行为）；正值钳到 [1 周期, 端点缓冲]。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("× 引擎周期（<=0 表示灌满）");

    if (locked) {
        ImGui::EndDisabled();
    }
    ImGui::TextDisabled("以上都是连接属性：改动于下次连接生效。");
}

} // namespace

// ---- 设置窗口（模态弹出，多 tab：外观 / 统计 / 高级）----
// 模态 = BeginPopupModal：imgui 自动给背景压暗（ImGuiCol_ModalWindowDimBg，
// NewFrame 里按 GetTopMostPopupModal 调 DimBgRatio）并拦截其他窗口的输入——
// 关闭前点不了主窗口的任何控件。p_open 与标题栏 X 按钮联动；自绘关闭按钮
// 需额外 CloseCurrentPopup()（只置 p_open 不会关掉当前弹出）。
//
// tab 请求位：菜单项 / 卡片「高级参数…」按钮置 UiState::settings_tab 后打开
// 本框，对应 tab 一旦被真正选中就清回 -1。不能每帧无脑 SetSelected——用户在
// 框内手动切走的 tab 会被拽回来（第 9 轮踩过的坑）；模态挡住主窗口输入，所以
// 请求只可能在框关闭时置位，不存在"开着框时被顶掉"的交错。
void draw_settings_window(UiState& s)
{
    if (!s.show_settings) {
        return;
    }
    ImGui::OpenPopup(kSettingsTitle);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // 固定尺寸 + 可拖动改大小（不再 AlwaysAutoResize）：统计 tab 的内容比屏幕
    // 还高时会被裁掉一截（用户 2026-10-18："设置→统计 显示不全"）。改成定高 +
    // 内容区可滚动后，超长的内容走滚动条而不是溢出视口；用户也能拖大。
    // 首帧尺寸必须给：hidden 帧窗口是初始窄宽，靠 AutoResize 反推会在下一帧
    // 按窄宽换行把高度炸开、底边溢出视口（曾致"东西显示在外面"）。
    const ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    const float max_h = std::max(320.0f, work.y - 40.0f);
    // 600×700：高级 tab 现在是"流请求 + 9 个播放滑条 + 播放与容错"三节，
    // 统计 tab 是九节全量明细；560 高只能看到最上面几节，首屏给足高度，内容
    // 仍可滚动，窗口也可拖大。主窗口宽 620，设置框 600 能在四周露出一点背景，
    // 不会完全盖住主窗口。
    ImGui::SetNextWindowSize(ImVec2(600.0f, std::min(700.0f, max_h)), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(480.0f, 320.0f), ImVec2(920.0f, max_h));
    if (ImGui::BeginPopupModal(kSettingsTitle, &s.show_settings, ImGuiWindowFlags_NoCollapse)) {
        if (!s.settings_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("%s", s.settings_error.c_str());
            ImGui::PopStyleColor();
            ImGui::Separator();
        }
        // Esc 关窗：这是所有桌面应用的肌肉记忆，且不需要键盘导航子系统的支持
        // （之前删掉的是"承诺了却做不到"的 Ctrl 组合键，不包含 Esc）。
        // 正在文本框里打字时不抢 Esc —— 那一下应该先退出编辑。
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::GetIO().WantTextInput) {
            s.show_settings = false;
            ImGui::CloseCurrentPopup();
        }
        const bool want_appearance = (s.settings_tab == kSettingsAppearance);
        const bool want_connection = (s.settings_tab == kSettingsConnection);
        const bool want_stats = (s.settings_tab == kSettingsStats);
        const bool want_advanced = (s.settings_tab == kSettingsAdvanced);

        // 四个 tab 的骨架一样：请求位命中就 SetSelected，画完把请求清回 -1，
        // 内容区 0×0 child 自行滚动。
        struct TabSpec {
            const char* label;
            const char* child_id;
            bool wanted;
            void (*draw)(UiState&);
        };
        const TabSpec tabs[] = {
            { "外观", "##tab_appearance", want_appearance, &draw_appearance_tab },
            { "连接", "##tab_connection", want_connection, &draw_connection_tab },
            { "统计", "##tab_stats", want_stats, &draw_stats_tab_editable },
            { "高级", "##tab_advanced", want_advanced, &draw_advanced_tab },
        };
        if (ImGui::BeginTabBar("##settings_tabs")) {
            for (const TabSpec& tab : tabs) {
                if (ImGui::BeginTabItem(tab.label, nullptr,
                        tab.wanted ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None)) {
                    if (tab.wanted) {
                        s.settings_tab = -1; // 请求已兑现
                    }
                    // 内容区填满 tab 以下的剩余高度：内容超高时自己出滚动条，
                    // 不会把窗口顶大（BeginChild 0×0 表示 吃掉当前可用区域）。
                    if (ImGui::BeginChild(tab.child_id, ImVec2(0.0f, 0.0f))) {
                        tab.draw(s);
                    }
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }

        // EndPopup 必须在 if 内：BeginPopupModal 返回 false 时（首帧测量帧 /
        // 关闭帧）内部已自行 EndPopup + ClosePopupToLevel（imgui.cpp:12724），
        // 此时当前窗口并不是弹窗，再调一次 EndPopup 必触发
        // "Calling EndPopup() in wrong window!" assert（曾致打开即崩）。
        ImGui::EndPopup();
    }
}

// ---- 关于窗口（模态弹出）----
void draw_about_window(UiState& s)
{
    if (!s.show_about) {
        return;
    }
    ImGui::OpenPopup("关于 Aqua Client");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // AlwaysAutoResize + PushTextWrapPos(0) 有个坑：hidden 帧窗口宽度还是初始窄宽，
    // 下一帧 TextWrapped 按这个窄宽换行 → 高度炸到接近视口高（实测 751/757），
    // 弹窗底边溢出视口（用户所见"东西显示在外面"）。给一个合理首帧宽度即可根治。
    ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("关于 Aqua Client", &s.show_about,
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            s.show_about = false;
            ImGui::CloseCurrentPopup();
        }
        // 正经开源项目的"关于"：名字 / 版本 / 一句话定位 / 用到的开源组件（可点）/
        // 仓库与问题反馈入口。不写阶段说明，不塞括注。
        ImGui::Text("Aqua Client");
        ImGui::TextDisabled("v%s（%s）", AQUA_CLIENT_CLI_VERSION, AQUA_GIT_HASH);
        ImGui::TextDisabled("音频流共享客户端");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        ImGui::SeparatorText("开源组件");
        // 只列组件名：许可证散在各项目的仓库里，写在关于窗里既占地方又容易过期
        // （用户 2026-10-18：把后缀去掉）。两列等宽排（用户同轮要求）：6 项占
        // 3 行，纵向高度与单列时的一半相当，窗口不用为此变高。
        struct Credit {
            const char* name;
            const char* url;
        };
        const Credit credits[] = {
            { "Dear ImGui", "https://github.com/ocornut/imgui" },
            { "SDL3", "https://github.com/libsdl-org/SDL" },
            { "spdlog", "https://github.com/gabime/spdlog" },
            { "Asio", "https://github.com/chriskohlhoff/asio" },
            { "vcpkg", "https://github.com/microsoft/vcpkg" },
        };
        constexpr int kCreditCount = static_cast<int>(sizeof(credits) / sizeof(credits[0]));
        if (ImGui::BeginTable("##credits", 2, ImGuiTableFlags_SizingStretchSame)) {
            for (int i = 0; i < kCreditCount; i += 2) {
                ImGui::TableNextRow();
                for (int c = 0; c < 2; ++c) {
                    ImGui::TableNextColumn();
                    const int idx = i + c;
                    if (idx < kCreditCount) {
                        ImGui::TextLinkOpenURL(credits[idx].name, credits[idx].url);
                    }
                }
            }
            ImGui::EndTable();
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::SeparatorText("项目");
        ImGui::TextLinkOpenURL("GitHub", "https://github.com/aquawius/aqua");
        ImGui::SameLine();
        ImGui::TextLinkOpenURL("问题反馈", "https://github.com/aquawius/aqua/issues");

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::TextWrapped("安全提示：Aqua 的 UDP 心跳没有认证，音频也未加密；"
                           "请勿将服务端直接暴露到公网。");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        if (ImGui::Button("关闭", ImVec2(-FLT_MIN, 0.0f))) {
            s.show_about = false;
            ImGui::CloseCurrentPopup(); // 只置 p_open 不会关当前弹出，必须显式关
        }
        // EndPopup 只在 BeginPopupModal 返回 true 时调用（false 时内部已配对，
        // 原因见 draw_settings_window 内的注释）。
        ImGui::EndPopup();
    }
}

} // namespace aqua::gui
