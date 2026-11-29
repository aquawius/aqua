#include "ui_server_internal.h"

#include "app_style.h"
#include "log_buffer.h"
#include "server_settings.h"
#include "ui_layout.h"
#include "ui_strings.h"

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>

namespace aqua::gui {
namespace {
using namespace server_ui_detail;

constexpr const char* kCodecNames[] = { "PCM（无损，码率由格式决定）", "Opus（有损，码率可调）" };
constexpr int kCodecCount = 2;

constexpr const char* kSettingsTitle = "设置";

void draw_appearance_tab(ServerUiState& s)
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
        ImGui::SetTooltip("%s", text(UiStringId::RoundingTooltipServer));
    }

    // 刷新率：main.cpp 的帧率节流直接读这个值（即时生效）。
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
        ImGui::SetTooltip("%s", text(UiStringId::RefreshRateTooltipServer));
    }
    // 实测帧率摆在右端：设置到底生效没有，一眼可见（不然只能凭"感觉顺不顺"）。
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
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::FontSize));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##font_size", &s.font_size, 12, 24, "%d px");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::FontSizeTooltip));
    }
    ImGui::TextDisabled("%s", text(UiStringId::FontSizeRange));

    ImGui::SeparatorText("运行日志");
    // GUI 不提供 Trace（kGuiMinLogLevel）；下标 = 级别 - 下限。
    static const char* const kLevelNames[] = { "Debug", "Info", "Warn", "Error" };
    if (s.log.min_level < kGuiMinLogLevel) {
        s.log.min_level = kGuiMinLogLevel;
    }
    if (s.log.min_level > kLogError) {
        s.log.min_level = kLogError;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("级别");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::BeginCombo("##set_log_level", kLevelNames[s.log.min_level - kGuiMinLogLevel])) {
        for (int i = kGuiMinLogLevel; i <= kLogError; ++i) {
            const bool selected = (i == s.log.min_level);
            if (ImGui::Selectable(kLevelNames[i - kGuiMinLogLevel], selected)) {
                s.log.min_level = i;
                s.log_level_from_cli = false;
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
    ImGui::Checkbox("自动滚动", &s.log.autoscroll);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("跟随尾部：有新日志且正停在底部时自动滚到底；\n"
                          "手动上滚会暂停跟随，回到底部即恢复。");
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志字号");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##log_font_size", &s.log.font_size, 10, 20, "%d px");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("只作用于运行日志的输出框，与上面的 UI 字号相互独立。");
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志行数");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##log_capacity", &s.log_capacity,
        kLogCapacityMin, kLogCapacityMax, "%d 行");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("运行日志最多保留多少行（环形缓冲，旧的自动挤出）。\n"
                          "日志量大时（例如 Debug 级别）建议 ≥ 5000，否则很快被冲掉。\n"
                          "Ctrl + 点击滑条可以直接输入数值。");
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
        s.log.min_level = kLogInfo;
        s.log_level_from_cli = false;
        s.log.autoscroll = true;
        s.log.font_size = 14;
        s.log_capacity = kLogCapacityDefault;
        s.log_file[0] = '\0';
        s.frame_rate_mode = 0;
        apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        save_server_settings(s); // 重置也要落盘，否则下次启动又回到旧值
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("恢复外观与运行日志的默认值；不会修改服务参数或当前会话。");
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("设置自动保存；失败原因会显示在设置窗口顶部。");
}

void draw_advanced_tab(ServerUiState& s)
{
    const ServerPhase phase = s.snapshot.phase;
    const bool busy = (phase == ServerPhase::Starting || phase == ServerPhase::Stopping);
    const bool editable = (phase != ServerPhase::Running) && !busy;

    ImGui::TextDisabled("改动于下次「启动服务」时生效%s。",
        editable ? "" : "；本次运行中不可修改");

    ImGui::BeginDisabled(!editable);

    // ---- 默认编码 ----
    ImGui::SeparatorText("默认编码");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("默认编码");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##adv_codec",
            kCodecNames[std::clamp(s.codec_index, 0, kCodecCount - 1)])) {
        for (int i = 0; i < kCodecCount; ++i) {
            if (ImGui::Selectable(kCodecNames[i], s.codec_index == i)) {
                s.codec_index = i;
                // 默认编码必须被允许；切过去时顺手把它打开，而不是留一个
                // "选中了一个被禁止的 codec" 的非法组合。
                if (i == 1) {
                    s.allow_opus = true;
                } else {
                    s.allow_pcm = true;
                }
                normalize_form_for_codec(s, false);
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("服务端自己的流、以及客户端没有指定编码器时的默认下发配置。\n"
                          "客户端仍可在允许范围内协商另一种编码。");
    }
    ImGui::TextDisabled("客户端没有指定编码器时的默认下发配置");

    // 允许客户端协商的编码：默认编码那一项锁成勾选（core 也要求它必须被允许）。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("允许客户端使用");
    ImGui::SameLine();
    for (int i = 0; i < kCodecCount; ++i) {
        if (i > 0) {
            ImGui::SameLine();
        }
        const bool is_default = (s.codec_index == i);
        bool& allow = (i == 1) ? s.allow_opus : s.allow_pcm;
        const char* label = (i == 1) ? "Opus" : "PCM";
        ImGui::BeginDisabled(is_default);
        if (ImGui::Checkbox(label, &allow) && !is_default) {
            // 至少保留一个；另一项被关掉时不能把默认编码这一项也关掉。
            if (!s.allow_pcm && !s.allow_opus) {
                allow = true;
            }
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (is_default) {
                ImGui::SetTooltip("默认编码必须被允许；想关掉它请先把默认编码切成另一个。");
            } else {
                ImGui::SetTooltip("允许客户端在连接时协商这个编码。\n"
                                  "关掉后只能使用默认编码。");
            }
        }
    }
    ImGui::TextDisabled("关掉某个编码后，客户端只能协商仍在列表里的编码；连接时会被明确拒绝。");

    // ---- 默认打包时长 ----
    ImGui::SeparatorText("默认打包时长");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("PCM 每包");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    ImGui::InputDouble("##adv_pcm_packet_ms", &s.default_pcm_packet_ms, 0.5, 1.0, "%.2f");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("默认编码为 PCM 的会话使用这个时长；\n"
                          "只请求 PCM、没有指定时长的客户端也用它。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms（0 < ms ≤ 100）");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Opus 每包");
    ImGui::SameLine();
    char opus_label[32];
    std::snprintf(opus_label, sizeof(opus_label), "%.1f ms", s.default_opus_packet_ms);
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##adv_opus_packet_ms", opus_label)) {
        for (int i = 0; i < kOpusPacketMsCount; ++i) {
            char item[32];
            std::snprintf(item, sizeof(item), "%.1f ms", kOpusPacketMsMenu[i]);
            const bool selected
                = std::fabs(s.default_opus_packet_ms - kOpusPacketMsMenu[i]) < 1e-9;
            if (ImGui::Selectable(item, selected)) {
                s.default_opus_packet_ms = kOpusPacketMsMenu[i];
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("默认编码为 Opus 的会话使用这个时长；\n"
                          "只请求 Opus、没有指定时长的客户端也用它。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms（仅 2.5 / 5 / 10 / 20）");
    ImGui::TextDisabled("实际包时长由 core 按会话采样率取整，启动后在「运行信息」里显示。");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("默认 Opus 码率");
    ImGui::SameLine();
    char kbps_label[32];
    std::snprintf(kbps_label, sizeof(kbps_label), "%u kbps", s.default_opus_kbps);
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##adv_opus_kbps", kbps_label)) {
        for (int i = 0; i < kOpusBitrateCount; ++i) {
            char item[32];
            std::snprintf(item, sizeof(item), "%u kbps", kOpusBitrateMenu[i]);
            const bool selected = s.default_opus_kbps == kOpusBitrateMenu[i];
            if (ImGui::Selectable(item, selected)) {
                s.default_opus_kbps = kOpusBitrateMenu[i];
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("客户端请求 Opus 但没有指定码率时，服务端下发这个值；\n"
                          "客户端显式请求时以请求值为准。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("kbps（客户端未指定时使用）");

    // ---- 音频格式 ----
    ImGui::SeparatorText("音频格式");
    if (ImGui::Checkbox("使用采集设备的默认格式", &s.follow_format)) {
        // 从"跟随设备"切到显式格式时，把上次留着的字段拉回当前默认编码的
        // 合法组合（Opus → 1–2 声道 / s16|f32；采样率由 core 做会话 SRC）。
        if (!s.follow_format) {
            normalize_form_for_codec(s, false);
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("推荐。采集设备保持自身默认格式；启动后，会话格式显示在\n"
                          "「服务」页的「会话格式」行，采集设备格式见 设置 → 统计。");
    }
    if (s.follow_format) {
        ImGui::TextDisabled("格式由采集设备决定；Opus 会话会自动重采样到 48 kHz。");
    } else {
        if (ImGui::BeginTable("##adv_fmt", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 84.0f);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch, 1.0f);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("采样率");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputInt("##adv_rate", &s.sample_rate, 100, 1000);
            s.sample_rate = std::clamp(s.sample_rate, 1, 768000);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("显式采集格式的采样率；设备不支持时启动会失败。\n"
                                  "Opus 会话会由采集侧自动重采样到 48 kHz。");
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("声道");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputInt("##adv_ch", &s.channels, 0, 0);
            s.channels = std::clamp(s.channels, 1, s.codec_index == 1 ? 2 : 64);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("显式采集格式的声道数；PCM 支持 1–64，Opus 支持 1–2。\n"
                                  "设备不支持时启动会失败。");
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("编码");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##adv_enc",
                    kEncodings[std::clamp(s.encoding_index, 0, kEncodingCount - 1)].name)) {
                for (int i = 0; i < kEncodingCount; ++i) {
                    // Opus 编码器只接受 s16/f32（s32/s24/u8 会直接建不出编码器），
                    // 所以收窄可选项而不是禁用整行——采集格式仍然可以自己选。
                    const bool allowed = (s.codec_index != 1)
                        || kEncodings[i].encoding == aqua::audio::AudioEncoding::PCM_S16LE
                        || kEncodings[i].encoding == aqua::audio::AudioEncoding::PCM_F32LE;
                    ImGui::BeginDisabled(!allowed);
                    if (ImGui::Selectable(kEncodings[i].name, s.encoding_index == i) && allowed) {
                        s.encoding_index = i;
                    }
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("显式采集格式的样本编码；Opus 只接受 PCM S16LE / F32LE。\n"
                                  "设备不支持时启动会失败，不会静默换格式。");
            }
            ImGui::EndTable();
        }
        if (s.codec_index == 1) {
            ImGui::TextDisabled("Opus 会话固定 48 kHz、1–2 声道、PCM S16LE/F32LE；\n"
                                "设备采样率不同时，采集侧会自动重采样（SRC）到 48 kHz。");
        } else {
            ImGui::TextDisabled("设备不支持该格式时启动会失败（不会静默改成别的格式）。");
        }
    }

    // ---- 会话 ----
    ImGui::SeparatorText("会话");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("会话超时");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const std::uint32_t timeout_step = 500;
    const std::uint32_t timeout_step_fast = 1000;
    ImGui::InputScalar("##session_timeout_ms", ImGuiDataType_U32, &s.session_timeout_ms,
        &timeout_step, &timeout_step_fast, "%u");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("客户端多久没有控制面 Keepalive 就判为掉线。\n"
                          "应明显大于客户端 1s 的 Keepalive 间隔。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("清理扫描");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const std::uint32_t reap_step = 50;
    const std::uint32_t reap_step_fast = 100;
    ImGui::InputScalar("##session_reap_interval_ms", ImGuiDataType_U32,
        &s.session_reap_interval_ms, &reap_step, &reap_step_fast, "%u");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("多久扫描一次超时会话。只影响清理的及时性，不影响音频路径。\n"
                          "建议不大于「会话超时」，否则死会话会多留一段时间。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms");
    ImGui::TextDisabled("超时默认 5000 ms、清理扫描默认 200 ms；只影响会话回收速度。");

    ImGui::EndDisabled();

    if (!editable) {
        ImGui::Separator();
        ImGui::TextDisabled("运行中不可修改：这些是启动时固化进 ServerRuntime 的参数。");
    }
}

} // namespace

namespace server_ui_detail {

void draw_settings_window(ServerUiState& s)
{
    if (!s.show_settings) {
        return;
    }
    ImGui::OpenPopup(kSettingsTitle);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
        ImVec2(0.5f, 0.5f));
    // 首帧尺寸必须给：hidden 帧窗口是初始窄宽，靠 AutoResize 反推会把高度炸开。
    const ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    const float max_h = std::max(320.0f, work.y - 40.0f);
    // 600×680：统计页现在覆盖 core 的全部诊断组，560 高只能看到最上面两组；
    // 首屏给足高度，内容仍可滚动，窗口也可拖大。
    ImGui::SetNextWindowSize(ImVec2(600.0f, std::min(680.0f, max_h)), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(480.0f, 320.0f), ImVec2(920.0f, max_h));
    if (ImGui::BeginPopupModal(kSettingsTitle, &s.show_settings, ImGuiWindowFlags_NoCollapse)) {
        if (!s.settings_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("%s", s.settings_error.c_str());
            ImGui::PopStyleColor();
            ImGui::Separator();
        }
        // Esc 关窗：正在文本框里打字时不抢 Esc——那一下应该先退出编辑。
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::GetIO().WantTextInput) {
            s.show_settings = false;
            ImGui::CloseCurrentPopup();
        }

        const bool want_appearance = (s.settings_tab == kSettingsAppearance);
        const bool want_stats = (s.settings_tab == kSettingsStats);
        const bool want_advanced = (s.settings_tab == kSettingsAdvanced);

        struct TabSpec {
            const char* label;
            const char* child_id;
            bool wanted;
            void (*draw)(ServerUiState&);
        };
        const TabSpec tabs[] = {
            { "外观", "##tab_appearance", want_appearance, &draw_appearance_tab },
            { "统计", "##tab_stats", want_stats, &draw_stats_tab },
            { "高级", "##tab_advanced", want_advanced, &draw_advanced_tab },
        };
        if (ImGui::BeginTabBar("##settings_tabs")) {
            for (const TabSpec& tab : tabs) {
                if (ImGui::BeginTabItem(tab.label, nullptr,
                        tab.wanted ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None)) {
                    if (tab.wanted) {
                        s.settings_tab = -1; // 请求已兑现
                    }
                    // 内容区填满 tab 以下的剩余高度：内容超高时自己滚动。
                    ImGui::BeginChild(tab.child_id, ImVec2(0.0f, 0.0f));
                    tab.draw(s);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }

        // EndPopup 必须在 if 内：BeginPopupModal 返回 false 时内部已自行 EndPopup。
        ImGui::EndPopup();
    }
}

} // namespace server_ui_detail
} // namespace aqua::gui
