#include "ui_server_internal.h"

#include "app_style.h"
#include "ui_format.h"
#include "ui_layout.h"

#include <aqua/audio/audio_error.h>
#include <aqua/audio/capture/capture_state.h>
#include <aqua/audio/devices/route_policy.h>
#include <aqua/runtime/runtime_state.h>

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

namespace aqua::gui {
namespace {
    using namespace server_ui_detail;

// 占位符：所有"启动后才有"的读数都用它（就是一个短横线），几何不随阶段跳动。
// 不要用整句话代替占位——那会让"这里本来该有个数"变成一段说明文字。
    constexpr const char* kDash = "-";

// 运行信息卡的"标签列"宽度：音频格式行与下面四行读数共用同一个值列，
// 竖着看过去值是一条线（这是这张卡唯一的对齐轴，改宽度只会让两边一起动）。
// 96px = 最宽的标签「合成 / 事件」+ 20px 呼吸位。
    constexpr float kValueX = 96.0f;

    const char* codec_text(aqua::audio::MediaCodecKind codec)
    {
        return codec == aqua::audio::MediaCodecKind::Opus ? "Opus" : "PCM";
    }

// 会话行的流格式完全取 StreamEntry 快照。packet_ms 已由实际 F / 采样率回算，
// 44.1 kHz 等不能整除的会话因此显示真实时长，而不是请求时的标称 ms。
    std::string session_stream_summary(const SessionRow& row)
    {
        if (!row.stream_known) {
            return kDash;
        }
        std::string value = std::string(codec_text(row.codec)) + " / "
            + format_sample_rate(static_cast<int>(row.sample_rate)) + " / "
            + format_channels(static_cast<int>(row.channels)) + " / "
            + encoding_name_of(row.encoding);
        if (row.packet_ms > 0.0) {
            value += " / " + format_ms(row.packet_ms);
        }
        if (row.codec == aqua::audio::MediaCodecKind::Opus
            && row.opus_bitrate_kbps != 0) {
            value += format_printf(" / %u kbps", row.opus_bitrate_kbps);
        }
        return value;
    }

// 采集统计里的帧数属于设备格式（capture_format），不是会话格式（audio_format）。
// Opus 会话固定 48 kHz，但设备可能是 44.1 kHz；混用会让所有采集毫秒读数偏 8.8%。
    std::uint32_t capture_rate_of(const aqua::diagnostics::ServerDiagnosticsSnapshot& d)
    {
        return d.capture_format.sample_rate != 0 ? d.capture_format.sample_rate
                                                 : d.audio_format.sample_rate;
    }

    const char* capture_state_text(aqua::audio::AudioCaptureState state)
    {
        using aqua::audio::AudioCaptureState;
        switch (state) {
        case AudioCaptureState::Active:
            return "采集中";
        case AudioCaptureState::Silent:
            return "静音";
        case AudioCaptureState::Quiescent:
            return "无数据";
        }
        return "未知";
    }

    const char* runtime_state_text(aqua::runtime::RuntimeState state)
    {
        using aqua::runtime::RuntimeState;
        switch (state) {
        case RuntimeState::Created:
            return "已创建";
        case RuntimeState::Starting:
            return "启动中";
        case RuntimeState::Running:
            return "运行中";
        case RuntimeState::Degraded:
            return "已降级";
        case RuntimeState::Stopping:
            return "停止中";
        case RuntimeState::Stopped:
            return "已停止";
        }
        return "未知";
    }

    const char* capture_source_text(aqua::audio::AudioCaptureSource source)
    {
        return (source == aqua::audio::AudioCaptureSource::INPUT_DEVICE) ? kCaptureSources[1]
                                                                         : kCaptureSources[0];
    }

    const char* route_owner_text(aqua::audio::RouteIntentOwner owner)
    {
        switch (owner) {
        case aqua::audio::RouteIntentOwner::None:
            return "跟随系统";
        case aqua::audio::RouteIntentOwner::Application:
            return "应用钉住";
        case aqua::audio::RouteIntentOwner::User:
            return "用户钉住";
        }
        return "未知";
    }

    const char* bool_text(bool value)
    {
        return value ? "是" : "否";
    }

// 帧数 → 毫秒。诊断快照里仍有帧单位（块 / 端点 / 时间线欠账），界面只在
// 有采样率时换算成毫秒；采样率未知时返回空串，由调用方决定占位。
    std::string ms_from_frames(std::uint64_t frames, std::uint32_t sample_rate)
    {
        if (sample_rate == 0) {
            return { };
        }
        return format_ms(static_cast<double>(frames) * 1000.0
            / static_cast<double>(sample_rate));
    }

// 时间跨度：短时用 ms，过 1 秒改秒（"20478 ms" 读起来像故障，"20.5 s" 才是
// 人真正想看的量级）。只用于断流/时间线这类可能很长的累计值。
    std::string format_span_ms(double ms)
    {
        if (!std::isfinite(ms)) {
            return "-";
        }
        if (std::fabs(ms) >= 1000.0) {
            return format_printf("%.1f s", ms / 1000.0);
        }
        return format_ms(ms);
    }

// 会话包时长（ms）：由 core 已解析的帧几何 + 会话采样率回算，**不显示 F 本身**。
    double packet_ms_of(const aqua::diagnostics::ServerDiagnosticsSnapshot& d)
    {
        if (d.frame_count == 0 || d.audio_format.sample_rate == 0) {
            return 0.0;
        }
        return d.audio_format.duration_ms(d.frame_count);
    }

// 延迟账本段名 → 中文。未知段名原样显示，新增段不会因为少一条映射而消失。
    const char* ledger_stage_text(const char* name)
    {
        if (name == nullptr) {
            return "未知";
        }
        if (std::string_view(name) == "ep") {
            return "采集端点";
        }
        if (std::string_view(name) == "blk") {
            return "采集块";
        }
        if (std::string_view(name) == "lag") {
            return "环积压";
        }
        if (std::string_view(name) == "enc") {
            return "编码";
        }
        return name;
    }

// 统计页面向用户显示；None 在 core 里是"没有错误"，不是一种错误名。
    const char* audio_error_text(aqua::audio::AudioError error)
    {
        return error == aqua::audio::AudioError::None ? "无"
                                                      : aqua::audio::audio_error_name(error);
    }

// stat_row / begin_stat_table / tone_warn / tone_error 在 common/ui_format.h +
// common/app_style.h（与 client 统计页共用同一份表格基建）。

    std::string device_label(const ServerUiState& s, const std::string& id)
    {
        for (const auto& device : s.devices) {
            if (device.id == id) {
                return device.name;
            }
        }
        return id; // 设备已拔出：显示 id 原文，比"音频设备"有信息量
    }

// ---- 音频格式行（与 client 遥测面板第一行同形）----
// 灰色标签 + 等宽格式串，一行读完；宽度不够时裁切，靠 tooltip 补全。
// 值本身由调用方给（未运行时是 "-" 占位），这里只负责排版，不判断阶段。
    void draw_format_line(const ServerUiState& s, const std::string& value)
    {
        ImGui::TextDisabled("会话格式");
        const float avail = std::max(48.0f, ImGui::GetWindowContentRegionMax().x - kValueX);

        const float mono_px = mono_size(s);
        const float dy = mono_baseline_dy(s);

        ImGui::SameLine(kValueX);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + dy);

        ImGui::PushFont(s.font_mono, mono_px);
        const bool clipped = ImGui::CalcTextSize(value.c_str()).x > avail;
        ImGui::PopFont();

        if (clipped) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushClipRect(p, ImVec2(p.x + avail, p.y + ImGui::GetTextLineHeight() + 2.0f), true);
        }
        ImGui::PushFont(s.font_mono, mono_px);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopFont();
        if (clipped) {
            ImGui::PopClipRect();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("服务端会话格式：编码 / 采样率 / 声道 / 编码输入 / 每包时长。\n"
                              "%s\n"
                              "PCM 会话的码率由格式直接决定；Opus 的实际码率由客户端协商。\n"
                              "客户端连上后自动跟随，不用手动配；想换格式去 设置 → 高级。",
                value.c_str());
        }
    }

// ---- 读数行：标签灰、值等宽，值列与音频格式行对齐 ----
// 这张卡不用表格：四行读数 + 一行格式属于同一份"规格"，表格的横竖线只会把它
// 切成两半、还和外框凑成两层框。分隔交给行距与标签列。
// tip 非空时整行（标签或值）悬停都能看到解释——主页上这些数字对不熟悉的用户
// 不直观，提示要写成大白话（用户 2026-11-06："提示尽量通俗易懂"）。
    void stat_line(const ServerUiState& s, const char* label, const std::string& value,
        const ImVec4* color = nullptr, const char* tip = nullptr)
    {
        const float mono_px = mono_size(s);
        const float dy = mono_baseline_dy(s);

        ImGui::TextDisabled("%s", label);
        if (tip != nullptr && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", tip);
        }
        ImGui::SameLine(kValueX);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + dy);
        ImGui::PushFont(s.font_mono, mono_px);
        if (color != nullptr) {
            ImGui::PushStyleColor(ImGuiCol_Text, *color);
        }
        ImGui::TextUnformatted(value.c_str());
        if (color != nullptr) {
            ImGui::PopStyleColor();
        }
        ImGui::PopFont();
        if (tip != nullptr && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", tip);
        }
    }

} // namespace

namespace server_ui_detail {

    void draw_config_card(ServerUiState& s)
    {
        const ServerSnapshot& snap = s.snapshot;
        const bool live = (snap.phase == ServerPhase::Running);
        const bool busy = (snap.phase == ServerPhase::Starting || snap.phase == ServerPhase::Stopping);
        const bool editable = !live && !busy;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        ImGui::BeginChild("##srv_config", ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

        ImGui::BeginDisabled(!editable);

    // ---- 两个端口（标签一行、输入一行）----
    // 地址不在这里：它按族在下面那张表里配，且**两条面共用同一个地址**。
        if (ImGui::BeginTable("##ports", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("tcp", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("udp", ImGuiTableColumnFlags_WidthStretch, 1.0f);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("TCP 端口（控制面）");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("UDP 端口（数据面）");

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##tcp_port", s.tcp_port, sizeof(s.tcp_port),
                ImGuiInputTextFlags_CharsDecimal);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("控制面端口，客户端「连接」页填的就是它。默认 50051。\n"
                                  "服务运行中只读，停止服务后可修改。");
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##udp_port", s.udp_port, sizeof(s.udp_port),
                ImGuiInputTextFlags_CharsDecimal);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("数据面 UDP 端口，IPv4 与 IPv6 共用。默认 50051（与控制面同号）。\n"
                                  "服务运行中只读，停止服务后可修改。");
            }
            ImGui::EndTable();
        }

    // ---- 网络族：控制面 + UDP 数据面逐族勾选与绑定地址 ----
    // 勾选框 = 是否服务该族（等价 CLI 的 --bind-ipv4/--bind-ipv6 none）。留空不再表示
    // "关闭"：两种表达方式并存时，界面上的空字符串到底算不算关，没人说得清。
        if (ImGui::BeginTable("##udp_bind", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("fam", ImGuiTableColumnFlags_WidthFixed, 78.0f);
            ImGui::TableSetupColumn("bind", ImGuiTableColumnFlags_WidthStretch, 1.0f);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Checkbox("IPv4", &s.ipv4_enabled);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("控制面与 UDP 数据面都服务 IPv4 客户端。\n"
                                  "取消勾选表示只开 IPv6（CLI 的 --bind-ipv4 none）。");
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!s.ipv4_enabled);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##udp_v4", "0.0.0.0", s.ipv4, sizeof(s.ipv4));
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("控制面与 UDP 数据面的 IPv4 socket 都使用此绑定地址。\n"
                                  "0.0.0.0 表示所有 IPv4 网卡。");
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Checkbox("IPv6", &s.ipv6_enabled);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("控制面与 UDP 数据面都服务 IPv6 客户端（v6-only socket）。\n"
                                  "取消勾选表示只开 IPv4。");
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!s.ipv6_enabled);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##udp_v6", "::", s.ipv6, sizeof(s.ipv6));
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("控制面与 UDP 数据面的 IPv6 socket 都使用此绑定地址。\n"
                                  ":: 表示所有 IPv6 网卡。");
            }
            ImGui::EndTable();
        }

    // ---- 采集来源 + 采集设备（并排：同一个决定的两半）----
    // 下拉框永远表示**意图**（跟随系统 / 钉住某个 id）；运行中"实际打开的是哪个"
    // 由下面那行「当前捕获：…」回答——两者在跟随系统时本来就可能不同。
        std::string current_label = kFollowSystemLabel;
        if (s.pin_device && !s.pinned_device_id.empty()) {
            current_label = device_label(s, s.pinned_device_id);
        }

        if (ImGui::BeginTable("##cap_pick", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("src", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("dev", ImGuiTableColumnFlags_WidthStretch, 1.7f);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("采集来源");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("采集设备");

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##cap_source",
                    kCaptureSources[std::clamp(s.capture_source, 0, kCaptureSourceCount - 1)])) {
                for (int i = 0; i < kCaptureSourceCount; ++i) {
                    if (ImGui::Selectable(kCaptureSources[i], s.capture_source == i)) {
                        if (s.capture_source != i) {
                            s.capture_source = i;
                        // 方向变了，固定的设备就不再属于这个列表：退回跟随系统。
                            s.pin_device = false;
                            s.pinned_device_id.clear();
                        }
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", s.capture_source == 1 ? "输入设备录麦克风，需要 INPUT 设备。" : "loopback 录系统输出，需要 OUTPUT 设备。");
            }

            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##cap_device", current_label.c_str())) {
                if (ImGui::Selectable(kFollowSystemLabel, !s.pin_device)) {
                    s.pin_device = false;
                    s.pinned_device_id.clear();
                }
                for (const auto& device : s.devices) {
                    if (device.id.empty()) {
                        continue;
                    }
                    const bool selected = s.pin_device && s.pinned_device_id == device.id;
                // 选具体设备 = 钉住它（与 client 一致：选完不用再勾一次）。
                    if (ImGui::Selectable(device.name.c_str(), selected)) {
                        s.pin_device = true;
                        s.pinned_device_id = device.id;
                    }
                }
                if (s.devices.empty()) {
                    ImGui::TextDisabled("（未枚举到设备）");
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) {
                if (live) {
                    ImGui::SetTooltip("本次运行锁定的采集设备（启动前选的）；\n"
                                      "实际打开的是哪个见下面那行「当前捕获」。");
                } else if (s.devices.empty()) {
                    ImGui::SetTooltip("%s", s.capture_source == 1 ? "没有枚举到输入设备：输入采集需要至少一个 INPUT 设备。" : "没有枚举到 loopback 输出设备：需要至少一个 OUTPUT 设备。");
                } else {
                    ImGui::SetTooltip("选具体设备即钉住它；钉住的设备消失时 server 会直接停止\n"
                                      "（不做静默换源）。");
                }
            }
            if (!s.enumeration_error.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, semantic_warn());
                ImGui::TextWrapped("设备枚举失败：%s（%s）", s.enumeration_error.c_str(),
                    s.devices.empty() ? "保留当前选择" : "保留上次成功列表与当前选择");
                ImGui::PopStyleColor();
            }
            ImGui::EndTable();
        }

    // ---- 固定使用此设备（右对齐；运行中把"当前捕获"写在它左边）----
        const ImGuiStyle& st = ImGui::GetStyle();
        const float pin_w = ImGui::GetFrameHeight() + st.ItemInnerSpacing.x
            + ImGui::CalcTextSize("固定使用此设备").x;

        if (live) {
        // 与 client 的「当前输出：…」同一形状：实际设备在左、勾选框贴右缘。
        // 诊断线程死后不展示冻结的旧设备读数。
            std::string actual_id;
            if (snap.diagnostics_live) {
                actual_id = snap.diag.capture_switch.active_device_id;
                if (actual_id.empty()) {
                    actual_id = snap.diag.capture_switch.requested_device_id;
                }
            }
            const std::string text = snap.diagnostics_live
                ? "当前捕获：" + (actual_id.empty() ? std::string(kFollowSystemLabel) : device_label(s, actual_id))
                : std::string("当前捕获：诊断不可用");
            const float avail = std::max(60.0f,
                ImGui::GetContentRegionAvail().x - pin_w - st.ItemSpacing.x * 2.0f);
            const bool clipped = ImGui::CalcTextSize(text.c_str()).x > avail;
            if (clipped) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::PushClipRect(p, ImVec2(p.x + avail, p.y + ImGui::GetTextLineHeight() + 2.0f),
                    true);
            }
            ImGui::TextDisabled("%s", text.c_str());
            if (clipped) {
                ImGui::PopClipRect();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", text.c_str());
            }
            ImGui::SameLine(0.0f, 0.0f);
            set_cursor_right_x(pin_w);
        } else {
            set_cursor_right_x(pin_w);
        }

    // 没选具体设备时"钉住"无对象可钉：禁用而不是让它看起来可点（点了也不生效）。
        const bool pin_possible = !s.pinned_device_id.empty();
        ImGui::BeginDisabled(!pin_possible);
        if (ImGui::Checkbox("固定使用此设备", &s.pin_device)) {
            if (!s.pin_device) {
            // 取消固定 = 真的跟随系统：下拉同步回到「系统默认（跟随）」，
            // 否则勾选框与下拉框的状态会互相矛盾。
                s.pinned_device_id.clear();
            }
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!pin_possible) {
                ImGui::SetTooltip("先在上面选一个具体设备，才能钉住它。");
            } else {
                ImGui::SetTooltip("勾选表示钉住下拉所选设备（设备消失则停止服务）；\n"
                                  "不勾表示跟随系统默认的该方向设备。");
            }
        }

        ImGui::EndDisabled();

    // ---- 大按钮：与 client 的连接按钮同一套位置语言（卡片底部、整行宽、较大字号）----
        const bool running = (live || snap.phase == ServerPhase::Starting);
        const char* action = running ? "停止服务" : "启动服务";
        ImGui::BeginDisabled(snap.phase == ServerPhase::Stopping);
        ImGui::Dummy(ImVec2(0.0f, 4.0f)); // 与 client 连接按钮同一个前置留白
        ImGui::PushFont(ImGui::GetFont(), ImGui::GetFontSize() * 1.25f);
        if (ImGui::Button(action, ImVec2(-FLT_MIN, 50.0f))) {
            toggle_server(s);
        }
        ImGui::PopFont();
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (snap.phase == ServerPhase::Stopping) {
                ImGui::SetTooltip("正在停止服务，请等待当前会话与音频设备释放。");
            } else {
                ImGui::SetTooltip(running ? "停止采集并断开所有客户端；当前会话参数会在停止后解锁。"
                                          : "按当前参数启动采集与 UDP 服务；运行中的参数不可修改。");
            }
        }

    // ---- 错误行：在大按钮的下面开一行，不放在卡片顶部 ----
    // 表单校验失败（form_error）与运行时启动失败/降级终止（status_detail）共用
    // 这一行。放顶部会让整张卡变高、下面所有内容一起下沉——错误恰恰是"点按钮
    // 之后"发生的事，紧跟着按钮出现在语义上也顺。没有错误时这一行完全不占位。
        if (!s.form_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("无法启动：%s", s.form_error.c_str());
            ImGui::PopStyleColor();
        } else if (snap.phase == ServerPhase::Failed && !snap.status_detail.empty()) {
        // 启动失败/运行时降级终止的原因不能只藏在状态栏 tooltip 里：异常的当下
        // 这一行就是用户最想看的东西。
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("%s", snap.status_detail.c_str());
            ImGui::PopStyleColor();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    void draw_runtime_card(ServerUiState& s)
    {
        const ServerSnapshot& snap = s.snapshot;
        const bool live = snap.diagnostics_live;
        const auto& d = snap.diag;
        const auto& r = snap.rates;

    // 统一的值/颜色包装：没在跑的时候一律是 "-"，不写句子、不写 0。
        const auto text = [live](std::string value) {
            return (live && !value.empty()) ? std::move(value) : std::string(kDash);
        };
        const auto tone = [live](bool condition, const ImVec4* color) {
            return (live && condition) ? color : nullptr;
        };

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        ImGui::BeginChild("##runtime_card", ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

        const float btn_w = ImGui::CalcTextSize("统计…").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("运行信息");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("这次运行在传什么、采得怎么样、发得出去吗。\n"
                              "下面每一行都可以悬停看解释。");
        }
        same_line_right(btn_w);
        if (ImGui::Button("统计…")) {
            s.settings_tab = kSettingsStats;
            s.show_settings = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("打开 设置 → 统计（会话 / 采集 / 队列 / 分发 / 网络的完整计数）");
        }
        ImGui::Separator();
        if (snap.phase == ServerPhase::Running && !snap.diagnostics_live) {
            if (!snap.diagnostics_error.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
                ImGui::TextWrapped("诊断已停止：%s", snap.diagnostics_error.c_str());
                ImGui::PopStyleColor();
            } else {
                ImGui::TextDisabled("正在收集诊断数据…");
            }
            ImGui::Separator();
        }

    // ---- 音频格式（一行）----
    // 字段顺序与 client 的音频格式行一致：编码 / 采样率 / 声道 / 码率 / 每包时长。
    // PCM 时码率就是线上码率；Opus 的码率由协商决定，不拿 PCM 字节数硬算。
        std::string format_line;
        if (d.audio_format.sample_rate > 0) {
            const bool opus = (d.codec == aqua::audio::MediaCodecKind::Opus);
            format_line = std::string(codec_text(d.codec)) + " / "
                + format_sample_rate(static_cast<int>(d.audio_format.sample_rate)) + " / "
                + format_channels(static_cast<int>(d.audio_format.channels)) + " / "
                + encoding_name_of(d.audio_format.encoding);
            if (!opus) {
                const std::uint32_t bytes_per_frame = d.audio_format.frame_bytes();
                if (bytes_per_frame > 0) {
                    format_line += format_printf(" / %u kbps",
                        bytes_per_frame * d.audio_format.sample_rate * 8 / 1000);
                }
            }
            if (const double packet_ms = packet_ms_of(d); packet_ms > 0.0) {
                format_line += " / 每包 " + format_ms(packet_ms);
            }
        }
        draw_format_line(s, text(format_line));
        if (live && !d.disabled_codec_detail.empty()) {
            stat_line(s, "协商能力", text(format_printf("PCM %s / Opus %s", d.allow_pcm_connection ? "开" : "关", d.allow_opus_connection ? "开" : "关")),
                tone(!d.allow_opus_connection, tone_warn()),
                d.disabled_codec_detail.c_str());
        }

    // ---- 采集读数（四行；不设小标题，行名自己说得清）----
    // 采集块/端点/恢复欠账/重采样丢弃属于设备格式；时间线跳帧属于会话格式。
        const std::uint32_t capture_rate = capture_rate_of(d);
        std::string state = capture_state_text(d.capture.state);
        state += " / " + format_rate(r.capture_fps) + " 帧/秒";
        if (capture_rate > 0) {
            state += "（期望 " + format_rate(capture_rate) + "）";
        }
        const bool quiescent = (d.capture.state == aqua::audio::AudioCaptureState::Quiescent)
            || (d.capture.current_quiescent_ms > 0);
        stat_line(s, "状态", text(state), tone(quiescent, tone_error()),
            "采集端现在有没有在干活。\n"
            "采集中：正常在录；静音：有数据但全是静音（系统没在放声音）；\n"
            "无数据：拿不到音频（设备被占用、被拔掉或驱动异常）。\n"
            "后面括号是期望值：实测帧率应当和采样率差不多，差太多说明采集不稳。");

    // 块/端点缓冲内部都是帧，这里换算成毫秒给用户看（用采集设备采样率，
    // 不是 Opus 会话固定的 48 kHz）。
        const std::uint32_t sample_rate = capture_rate;
        const std::uint32_t session_rate = d.audio_format.sample_rate != 0
            ? d.audio_format.sample_rate
            : capture_rate;
        std::string blocks;
        if (d.capture.packet_frames_last > 0) {
            const std::string last_ms = ms_from_frames(d.capture.packet_frames_last, sample_rate);
            blocks = last_ms.empty() ? format_printf("块 %u 帧", d.capture.packet_frames_last)
                                     : "块 " + last_ms;
            if (d.capture.packet_frames_min > 0) {
                const std::string min_ms = ms_from_frames(d.capture.packet_frames_min, sample_rate);
                const std::string max_ms = ms_from_frames(d.capture.packet_frames_max, sample_rate);
                if (!min_ms.empty() && !max_ms.empty()) {
                    blocks += "（" + min_ms + " – " + max_ms + "）";
                } else {
                    blocks += format_printf("（%u–%u 帧）", d.capture.packet_frames_min,
                        d.capture.packet_frames_max);
                }
            }
        }
        if (d.capture.endpoint_buffer_frames > 0) {
            if (!blocks.empty()) {
                blocks += " / ";
            }
            const std::string endpoint_ms
                = ms_from_frames(d.capture.endpoint_buffer_frames, sample_rate);
            blocks += endpoint_ms.empty() ? format_printf("端点 %u 帧", d.capture.endpoint_buffer_frames)
                                          : "端点 " + endpoint_ms;
        }
        stat_line(s, "块 / 端点", text(blocks), nullptr,
            "每次从系统拿到多少音频（括号里是最近的最小–最大），以及采集端点的缓冲区有多大。\n"
            "都换算成毫秒显示：端点缓冲越大，采集侧延迟下限越高。");

    // ---- 分发：采到了 ≠ 发出去了 ----
    // 上面几行都是采集侧，回答"有没有采到"；没有客户端时 dispatcher 会整帧跳过
    // （编码 / 广播都是 0），所以"采到"不等于"客户端听得到"。这一行是主页上唯一
    // 回答"发出去没有、占多少带宽"的读数。发送量还受客户端数量、Opus 码率和
    // 协议开销影响，不能直接等同于会话音频的标称码率。
        std::string dispatch;
        const std::size_t connected_clients = static_cast<std::size_t>(std::count_if(
            snap.sessions.begin(), snap.sessions.end(),
            [](const SessionRow& row) { return row.connected; }));
        if (live) {
            dispatch = format_rate(r.broadcast_fps) + " 帧/秒 / "
                + format_rate(r.tx_pps_total()) + " 包/秒";
            const double kbps = r.tx_bytes_per_s * 8.0 / 1000.0;
            if (kbps > 0.0) {
                dispatch += (kbps >= 1000.0) ? " / " + format_printf("%.1f Mbps", kbps / 1000.0)
                                             : " / " + format_printf("%.0f kbps", kbps);
            }
            if (connected_clients == 0) {
                dispatch += "（无客户端）";
            }
        }
    // 有已建立 UDP association 的客户端却一个包都没发出去才是故障；
    // Created（TCP 已连、还没收到首个 heartbeat）不发是正常状态，不标色。
        const bool not_sending = live && connected_clients > 0 && r.tx_pps_total() < 1.0;
        stat_line(s, "分发", text(dispatch), tone(not_sending, tone_error()),
            "服务端有没有真的把声音发出去：每秒广播多少帧、发出多少个包、占多少带宽。\n"
            "没有已建立连接的客户端时这里是 0（不发无用包，正常）；有客户端却是 0 才说明发不出去。\n"
            "发送量是所有客户端的总和；Opus 码率、客户端数量及协议开销都会影响它。");

        const auto worst = std::max(d.capture.current_quiescent_ms, d.capture.max_quiescent_ms);
        stat_line(s, "断流",
            text(format_printf("%llu 次 / 当前 %s / 最长 %s",
                static_cast<unsigned long long>(d.capture.quiescent_events),
                format_span_ms(static_cast<double>(d.capture.current_quiescent_ms)).c_str(),
                format_span_ms(static_cast<double>(worst)).c_str())),
            tone(quiescent, tone_warn()),
            "采集端没拿到数据的次数与时长。\n"
            "理想值是 0 次；出现次数说明采集被系统打断过（切设备、系统忙），\n"
            "这期间客户端会自行掩盖/静音。当前 > 0 表示此刻还在断流。");

        std::string timeline;
        if (sample_rate > 0) {
            timeline = "恢复欠账 "
                + format_span_ms(static_cast<double>(d.capture.last_resume_gap_frames) * 1000.0
                    / static_cast<double>(sample_rate));
        } else {
            timeline = format_printf("恢复欠账 %llu 帧", d.capture.last_resume_gap_frames);
        }
        timeline += " / 时间线缺口 " + format_span_ms(d.capture.last_timeline_gap_ms);
        if (d.capture.timeline_skipped_frames > 0) {
            if (session_rate > 0) {
                timeline += " / 跳过 "
                    + format_span_ms(static_cast<double>(d.capture.timeline_skipped_frames) * 1000.0
                        / static_cast<double>(session_rate));
            } else {
                timeline += format_printf(" / 跳过 %llu 帧", d.capture.timeline_skipped_frames);
            }
        }
        if (d.capture.resample_dropped_frames > 0) {
            if (sample_rate > 0) {
                timeline += " / 重采样丢弃 "
                    + format_span_ms(static_cast<double>(d.capture.resample_dropped_frames) * 1000.0
                        / static_cast<double>(sample_rate));
            } else {
                timeline += format_printf(" / 重采样丢弃 %llu 帧",
                    d.capture.resample_dropped_frames);
            }
        }
        timeline += format_printf(" / 不连续 %llu",
            static_cast<unsigned long long>(d.capture.data_discontinuity_events));
        stat_line(s, "时间线", text(timeline), nullptr,
            "恢复欠账：采集后端报的「源停顿后时间线前进了多少」（已换算成毫秒）；\n"
            "时间线缺口：时间线自己按系统时钟补进时间戳的空洞；\n"
            "跳过：累计跳过的源内容时长；不连续：系统告知音频流被重建的次数。\n"
            "几个数不同源，不能相加；偶尔出现正常，持续增长说明采集跟不上。");

        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    void draw_sessions(const ServerUiState& s)
    {
        const ServerSnapshot& snap = s.snapshot;
        const auto& rows = snap.sessions;

        const float pad_x = 12.0f;
        const float pad_y = 10.0f;
    // 减去 2px：卡片自己也要占边框的那一点高度，否则页面会多出一条滚动条。
    // 下限 160 = 标题行 + 表头 + **3 行数据** + 内边距（实测默认字号下：卡片顶到
    // 第一行数据 72px，行高 24px，底部留白 10px）。窗口高度不够时宁可让整页滚动，
    // 也不要把会话表压成"只剩表头"的一条缝——曾经的下限是 96（≈1 行），窗口一矮，
    // 已连接的客户端那一行就被顶出卡片，看着像"没连上"（用户 2026-11-06）。
    // 窗口够高时这张卡照旧吃满剩余高度（会话行多时在表内滚动，页面不动）。
        const float card_h = std::max(ImGui::GetContentRegionAvail().y - 2.0f, 160.0f);

    // 永远渲染：没有会话（或服务没跑）时表里给一行 "-"，不用整句话占位。
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));
        ImGui::BeginChild("##sessions_card", ImVec2(0.0f, card_h), ImGuiChildFlags_Borders);

    // 标题行：左「会话」，右数量。数量是"此刻有多少条"，与表里的行一一对应。
    // 会话列表也来自诊断线程；线程异常时不能把旧列表冒充实时会话。
        const std::string count = snap.diagnostics_live ? format_printf("%zu 个", rows.size())
                                                        : std::string(kDash);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("会话");
        same_line_right(ImGui::CalcTextSize(count.c_str()).x);
        ImGui::TextDisabled("%s", count.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("SessionManager 里存活的会话数（Created 等首包 + Connected）");
        }
        ImGui::Separator();

    // 空态只画"表头 + 一行占位"，表格按内容自适应高度，卡片剩余部分留白——
    // 满高表格的内部竖线会把整片空白切成格子，看起来像"坏掉的表"（用户实测）。
    // 有会话时才铺满并滚动。
        const bool empty = !snap.diagnostics_live || rows.empty();
    // 窗口被拖到极矮时 avail 可能为负：BeginTable 的 outer_size 不接受负值。
        const float avail_h = ImGui::GetContentRegionAvail().y;
        const float table_h = empty
            ? 0.0f // 0 = BeginTable 按内容自适应（表头 + 一行）
            : (avail_h > 0.0f ? avail_h : 0.0f);
        const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV
            | ImGuiTableFlags_BordersInnerH
            | (empty ? ImGuiTableFlags_None : ImGuiTableFlags_ScrollY)
            | ImGuiTableFlags_ScrollX
            | ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##sessions", 7, flags, ImVec2(0.0f, table_h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
        // 列序：会话号 → 客户端名 → 流格式 → 地址 → 族 → 状态 → 存活。
        // 名字紧跟在会话号后面（"这是谁"比"它连在哪"更常被问）；「最近活跃」已去掉
        // （用户 2026-11-06：没有必要显示），省下的宽度给名字列。
            ImGui::TableSetupColumn("会话", ImGuiTableColumnFlags_WidthFixed, 88.0f);
            ImGui::TableSetupColumn("客户端名", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("流格式", ImGuiTableColumnFlags_WidthStretch, 3.2f);
            ImGui::TableSetupColumn("地址", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableSetupColumn("族", ImGuiTableColumnFlags_WidthFixed, 42.0f);
            ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthFixed, 78.0f);
            ImGui::TableSetupColumn("存活", ImGuiTableColumnFlags_WidthFixed, 66.0f);
            ImGui::TableHeadersRow();

            if (empty) {
                ImGui::TableNextRow();
                for (int col = 0; col < 7; ++col) {
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(kDash);
                }
            } else {
                for (const SessionRow& row : rows) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", static_cast<unsigned>(row.id));
                    ImGui::TableNextColumn();
                    if (row.name.empty()) {
                        ImGui::TextDisabled("未上报");
                    } else {
                        ImGui::TextUnformatted(row.name.c_str());
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("客户端在 Connect 里自报的名字（client_name，1–128 字节）\n%s",
                                row.name.c_str());
                        }
                    }
                    ImGui::TableNextColumn();
                    const std::string stream = session_stream_summary(row);
                    if (!row.stream_known) {
                        ImGui::TextDisabled("%s", kDash);
                    } else {
                        ImGui::TextUnformatted(stream.c_str());
                    }
                    if (ImGui::IsItemHovered()) {
                        if (!row.stream_known) {
                            ImGui::SetTooltip("该会话尚未协商流，或流已释放。");
                        } else {
                            ImGui::SetTooltip("客户端实际协商的流格式：\n%s\n"
                                              "F=%u 帧 / stream_id=%u / ssrc=0x%08X",
                                stream.c_str(), row.packet_frames, row.stream_id, row.ssrc);
                        }
                    }
                    ImGui::TableNextColumn();
                    if (row.endpoint.empty()) {
                        ImGui::TextDisabled("等首个 heartbeat");
                    } else {
                        ImGui::TextUnformatted(row.endpoint.c_str());
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s（NAT 映射后的观测地址）", row.endpoint.c_str());
                        }
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(row.family == 4 ? "v4" : row.family == 6 ? "v6"
                                                                                    : "-");
                    ImGui::TableNextColumn();
                    if (row.connected) {
                        ImGui::TextUnformatted("已连接");
                    } else {
                        ImGui::TextColored(semantic_warn(), "等首包");
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(format_duration(row.age_s).c_str());
                }
            }
            ImGui::EndTable();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    void draw_stats_tab(ServerUiState& s)
    {
        const ServerSnapshot& snap = s.snapshot;
        const bool live = snap.diagnostics_live;
        const auto& d = snap.diag;
        const auto& r = snap.rates;
    // 采集侧帧 → ms 必须用设备格式；时间线跳帧 → ms 用会话格式。
        const std::uint32_t sample_rate = capture_rate_of(d);
        const std::uint32_t session_rate = d.audio_format.sample_rate != 0
            ? d.audio_format.sample_rate
            : sample_rate;

        const auto text = [live](std::string value) {
            return (live && !value.empty()) ? std::move(value) : std::string(kDash);
        };
        const auto tone = [live](bool condition, const ImVec4* color) {
            return (live && condition) ? color : nullptr;
        };
        const auto ull = [](auto value) { return static_cast<unsigned long long>(value); };

    // 帧 → 毫秒；采样率未知时回退到帧原文。只用于诊断展示，不参与任何决策。
        const auto frames_text = [sample_rate](std::uint64_t frames) {
            const std::string ms = ms_from_frames(frames, sample_rate);
            return ms.empty() ? format_printf("%llu 帧", static_cast<unsigned long long>(frames))
                              : ms;
        };
    // 时间线/断流可能累积到几十秒；超过 1 秒改秒显示，避免"20478 ms"这种
    // 看着像故障的读数。
        const auto frames_span_text = [sample_rate](std::uint64_t frames) {
            if (sample_rate == 0) {
                return format_printf("%llu 帧", static_cast<unsigned long long>(frames));
            }
            return format_span_ms(static_cast<double>(frames) * 1000.0
                / static_cast<double>(sample_rate));
        };
        const auto session_frames_span_text = [session_rate](std::uint64_t frames) {
            if (session_rate == 0) {
                return format_printf("%llu 帧", static_cast<unsigned long long>(frames));
            }
            return format_span_ms(static_cast<double>(frames) * 1000.0
                / static_cast<double>(session_rate));
        };

        if (snap.phase == ServerPhase::Running && !snap.diagnostics_live) {
            if (!snap.diagnostics_error.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
                ImGui::TextWrapped("诊断已停止：%s", snap.diagnostics_error.c_str());
                ImGui::PopStyleColor();
            } else {
                ImGui::TextDisabled("正在收集诊断数据…");
            }
            return; // 不把最后一拍冻结值继续当实时统计展示
        }
        ImGui::TextDisabled("每 500 ms 采一次；累计值自本次启动起算，速率是最近两次快照的差。");

    // ---- 运行时与音频契约 ----
        ImGui::SeparatorText("运行时与音频契约");
        if (begin_stat_table("##st_audio", 112.0f)) {
            stat_row(s, "运行时", text(std::string(runtime_state_text(d.state))));
            stat_row(s, "采集运行", text(bool_text(d.capture_running)));
        // 错误来自并行通道（ServerSnapshot::audio_error），不在 diag 快照里
        // ——与客户端同一契约。
            stat_row(s, "音频错误",
                text(std::string(audio_error_text(snap.audio_error))),
                tone(snap.audio_error != aqua::audio::AudioError::None, tone_error()));

            std::string format;
            if (d.audio_format.sample_rate > 0) {
                const bool opus = (d.codec == aqua::audio::MediaCodecKind::Opus);
                format = std::string(codec_text(d.codec)) + " / "
                    + format_sample_rate(static_cast<int>(d.audio_format.sample_rate)) + " / "
                    + format_channels(static_cast<int>(d.audio_format.channels)) + " / "
                    + encoding_name_of(d.audio_format.encoding);
                if (!opus) {
                    const std::uint32_t bytes_per_frame = d.audio_format.frame_bytes();
                    if (bytes_per_frame > 0) {
                        format += format_printf(" / %u kbps",
                            bytes_per_frame * d.audio_format.sample_rate * 8 / 1000);
                    }
                }
            }
            stat_row(s, "会话格式", text(format));
            std::string capture_format;
            if (d.capture_format.sample_rate > 0) {
                capture_format = format_sample_rate(static_cast<int>(d.capture_format.sample_rate))
                    + " / " + format_channels(static_cast<int>(d.capture_format.channels)) + " / "
                    + encoding_name_of(d.capture_format.encoding);
            }
            stat_row(s, "采集格式", text(capture_format));
            const double packet_ms = packet_ms_of(d);
            stat_row(s, "每包时长", text(packet_ms > 0.0 ? format_ms(packet_ms) : std::string()));
            stat_row(s, "协商能力", text(format_printf("PCM %s / Opus %s", d.allow_pcm_connection ? "开" : "关", d.allow_opus_connection ? "开" : "关")));
            if (!d.disabled_codec_detail.empty()) {
                stat_row(s, "能力限制", text(d.disabled_codec_detail),
                    tone(true, tone_warn()));
            }
            ImGui::EndTable();
        }

    // ---- 会话（对称 client 的「会话与路由」：一行一指标）----
        ImGui::SeparatorText("会话");
        if (begin_stat_table("##st_sess", 112.0f)) {
            stat_row(s, "存活会话", text(format_printf("%zu", d.session.active)));
            stat_row(s, "累计建立", text(format_printf("%llu", ull(d.session.created))));
            stat_row(s, "已连接", text(format_printf("%llu", ull(d.session.connected))));
            stat_row(s, "续命", text(format_printf("%llu", ull(d.session.refreshed))));
            stat_row(s, "移除", text(format_printf("%llu", ull(d.session.removed))));
            stat_row(s, "过期", text(format_printf("%llu", ull(d.session.expired))));
            stat_row(s, "清空移除", text(format_printf("%llu", ull(d.session.removed_by_clear))));
            stat_row(s, "活跃会话数", text(d.session.activity_count > 0 ? format_printf("%zu", d.session.activity_count) : std::string(kDash)));
            stat_row(s, "最新活跃年龄", text(d.session.activity_count > 0 ? format_printf("%llu ms", ull(d.session.activity_newest_age_ms)) : std::string(kDash)));
        // 最久未动 + 超时阈值：两个量强相关（读数的意义全靠阈值）。
            const double timeout_ms = static_cast<double>(
                std::max<std::uint32_t>(1U, s.session_timeout_ms));
            stat_row(s, "最久未动", text(d.session.activity_count > 0 ? format_printf("%llu ms（超时 %.0f ms）", ull(d.session.activity_oldest_age_ms), timeout_ms) : std::string(kDash)),
                tone(d.session.activity_count > 0
                        && static_cast<double>(d.session.activity_oldest_age_ms) >= timeout_ms * 0.8,
                    tone_warn()));
            stat_row(s, "最老会话", text(d.session.session_age_ms > 0 ? format_duration(static_cast<double>(d.session.session_age_ms) / 1000.0) : std::string(kDash)));
            ImGui::EndTable();
        }
    // ---- 采集（server 独有：数据处理流程第一段）----
        ImGui::SeparatorText("采集");
        if (begin_stat_table("##st_cap", 112.0f)) {
            const bool quiescent = (d.capture.state == aqua::audio::AudioCaptureState::Quiescent)
                || (d.capture.current_quiescent_ms > 0);
            stat_row(s, "状态", text(std::string(capture_state_text(d.capture.state))),
                tone(quiescent, tone_error()));
            stat_row(s, "采集速率", text(format_rate(r.capture_fps)));
            stat_row(s, "回调次数", text(format_printf("%llu", ull(d.capture.callbacks))));
            stat_row(s, "静音回调", text(format_printf("%llu", ull(d.capture.silent_callbacks))));
        // 事件计数：五个量分列（此前一行 5 段 / 拼接，读不出哪个涨了）。
            stat_row(s, "音频事件", text(format_printf("%llu", ull(d.capture.audio_events))));
            stat_row(s, "包查询", text(format_printf("%llu", ull(d.capture.packet_queries))));
            stat_row(s, "空包", text(format_printf("%llu", ull(d.capture.packet_empty))));
            stat_row(s, "包就绪", text(format_printf("%llu", ull(d.capture.packets_ready))));
            stat_row(s, "取缓冲成功", text(format_printf("%llu", ull(d.capture.get_buffer_success))));
            stat_row(s, "已采帧", text(format_printf("%llu", ull(d.capture.captured_frames))));
            stat_row(s, "已采字节", text(format_bytes(d.capture.captured_bytes)));
        // 数据块几何：最近/最小/最大是同一量的三个统计面，强相关放一行。
            stat_row(s, "数据块", text(format_printf("最近 %s / 最小 %s / 最大 %s", frames_text(d.capture.packet_frames_last).c_str(), (d.capture.packet_frames_min > 0 ? frames_text(d.capture.packet_frames_min) : std::string("—")).c_str(), (d.capture.packet_frames_max > 0 ? frames_text(d.capture.packet_frames_max) : std::string("—")).c_str())));
            const std::string endpoint = ms_from_frames(d.capture.endpoint_buffer_frames, sample_rate);
            stat_row(s, "端点缓冲", text(endpoint.empty() ? format_printf("%u 帧", d.capture.endpoint_buffer_frames) : format_printf("%s（%u 帧）", endpoint.c_str(), d.capture.endpoint_buffer_frames)));
        // 断流：次数 + 时长统计面是同一现象的计数/时长，强相关放一行。
            stat_row(s, "断流", text(format_printf("%llu 次 / 累计 %s（当前 %s / 最长 %s）", ull(d.capture.quiescent_events), format_span_ms(static_cast<double>(d.capture.quiescent_ms)).c_str(), format_span_ms(static_cast<double>(d.capture.current_quiescent_ms)).c_str(), format_span_ms(static_cast<double>(std::max(d.capture.current_quiescent_ms, d.capture.max_quiescent_ms))).c_str())),
                tone(quiescent, tone_warn()));
            stat_row(s, "恢复欠账", text(frames_span_text(d.capture.last_resume_gap_frames)));
            stat_row(s, "时间线缺口", text(format_span_ms(d.capture.last_timeline_gap_ms)));
            stat_row(s, "跳过帧", text(session_frames_span_text(d.capture.timeline_skipped_frames)));
            stat_row(s, "重采样丢弃",
                text(frames_span_text(d.capture.resample_dropped_frames)),
                tone(d.capture.resample_dropped_frames > 0, tone_warn()));
        // 事件归属：四个量分列。
            stat_row(s, "陈旧事件丢弃", text(format_printf("%llu", ull(d.capture.stale_events_dropped))));
            stat_row(s, "陈旧状态丢弃", text(format_printf("%llu", ull(d.capture.stale_state_events_dropped))));
            stat_row(s, "不连续", text(format_printf("%llu", ull(d.capture.data_discontinuity_events))));
            stat_row(s, "位置无效", text(format_printf("%llu", ull(d.capture.position_invalid_events))));
        // 时钟代次：stream_generation / position_epoch / pos_valid 是一次
        // 时钟建立的三个面，强相关放一行。
            stat_row(s, "时钟代次", text(format_printf("%llu / %llu / 位置%s", ull(d.capture.stream_generation), ull(d.capture.position_epoch), d.capture.pos_valid ? "有效" : "未建立")));
        // 时钟探针：first : last 是同一量的两个端点，强相关放一行。
            stat_row(s, "设备位置", text(format_printf("%llu : %llu", ull(d.capture.first_device_position), ull(d.capture.last_device_position))));
            stat_row(s, "QPC", text(format_printf("%llu : %llu ns", ull(d.capture.first_qpc_ns), ull(d.capture.last_qpc_ns))));
            stat_row(s, "位置帧", text(format_printf("%llu : %llu", ull(d.capture.first_position_captured_frames), ull(d.capture.last_position_captured_frames))));
            stat_row(s, "稳定时钟", text(format_printf("%llu : %llu ns", ull(d.capture.first_position_steady_ns), ull(d.capture.last_position_steady_ns))));
            ImGui::EndTable();
        }
    // ---- 采集切换（server 独有）----
        ImGui::SeparatorText("采集切换");
        if (begin_stat_table("##st_switch", 112.0f)) {
        // 状态与结果是一笔事务的两个面，强相关放一行。
            stat_row(s, "状态 / 结果", text(format_printf("%s / %s", aqua::audio::capture_switch_state_name(d.capture_switch.state), aqua::audio::switch_outcome_name(d.capture_switch.last_outcome))));
            stat_row(s, "路由归属", text(std::string(route_owner_text(d.capture_switch.route))));
            stat_row(s, "采集来源", text(std::string(capture_source_text(d.capture_switch.source))));
            stat_row(s, "实际设备",
                text(d.capture_switch.active_device_id.empty()
                        ? std::string(kDash)
                        : d.capture_switch.active_device_id));
            stat_row(s, "请求设备",
                text(d.capture_switch.requested_device_id.empty()
                        ? std::string("跟随系统")
                        : d.capture_switch.requested_device_id));
        // 最近切换：原因 + 耗时是一笔事务的两个面，强相关放一行。
            stat_row(s, "最近切换", text(format_printf("%s / %llu ms", audio_error_text(d.capture_switch.last_switch_error), ull(d.capture_switch.last_switch_duration_ms))),
                tone(d.capture_switch.last_switch_error != aqua::audio::AudioError::None,
                    tone_warn()));
            ImGui::EndTable();
        }
    // ---- 分帧与环（server 独有：数据处理流程中段）----
        ImGui::SeparatorText("分帧与环");
        if (begin_stat_table("##st_ring", 112.0f)) {
            stat_row(s, "输入块", text(format_printf("%llu", ull(d.packetizer.input_blocks))));
            stat_row(s, "输入字节", text(format_bytes(d.packetizer.input_bytes)));
            stat_row(s, "输出帧", text(format_printf("%llu", ull(d.packetizer.frames_emitted))));
            stat_row(s, "未对齐丢弃", text(format_printf("%llu 块", ull(d.packetizer.rejected_unaligned_blocks))),
                tone(d.packetizer.rejected_unaligned_blocks > 0, tone_warn()));
            stat_row(s, "环积压", text(format_ms(d.ring.backlog_ms)));
            stat_row(s, "环写入", text(format_printf("%llu 帧", ull(d.ring.written_frames))));
            stat_row(s, "环跳过", text(format_printf("%llu 帧", ull(d.ring.skipped_frames))),
                tone(d.ring.skipped_frames > 0, tone_warn()));
            ImGui::EndTable();
        }

    // ---- 分发（server 独有：编码 + 广播）----
        ImGui::SeparatorText("分发");
        if (begin_stat_table("##st_disp", 112.0f)) {
        // 帧数与速率是同一计数的两种口径，强相关放一行。
            stat_row(s, "编码帧", text(format_printf("%llu（%s/秒）", ull(d.dispatcher.frames_encoded), format_rate(r.encoded_fps).c_str())));
            stat_row(s, "广播帧", text(format_printf("%llu（%s/秒）", ull(d.dispatcher.frames_broadcast), format_rate(r.broadcast_fps).c_str())));
            stat_row(s, "无客户端帧", text(format_printf("%llu（%s/秒）", ull(d.dispatcher.frames_without_clients), format_rate(r.no_client_fps).c_str())));
            stat_row(s, "编码失败", text(format_printf("%llu", ull(d.dispatcher.encode_failures))),
                tone(d.dispatcher.encode_failures > 0, tone_warn()));
            stat_row(s, "分发失败", text(format_printf("%llu", ull(d.dispatcher.dispatch_failures))),
                tone(d.dispatcher.dispatch_failures > 0, tone_warn()));
            stat_row(s, "交接丢弃", text(format_printf("%llu 帧", ull(d.dispatcher.dropped_frames))),
                tone(d.dispatcher.dropped_frames > 0, tone_warn()));
            stat_row(s, "发布帧", text(format_printf("%llu", ull(d.dispatcher.published_frames))));
            stat_row(s, "唤醒次数", text(format_printf("%llu", ull(d.dispatcher.worker_wakeups))));
            stat_row(s, "实发帧", text(format_printf("%llu", ull(d.dispatcher.paced_sends))));
            stat_row(s, "追赶补发", text(format_printf("%llu 帧", ull(d.dispatcher.catchup_drains))));
            stat_row(s, "追赶唤醒", text(format_printf("%llu 次", ull(d.dispatcher.catchup_bursts))));
            stat_row(s, "单次最大实发", text(format_printf("%u 帧", d.dispatcher.max_burst)));
            stat_row(s, "丢拍", text(format_printf("%llu", ull(d.dispatcher.phase_resets))),
                tone(d.dispatcher.phase_resets > 0, tone_warn()));
            stat_row(s, "块龄均值", text(format_ms(d.dispatcher.block_age_ms)));
            stat_row(s, "块龄 P99", text(format_ms(d.dispatcher.block_age_p99_ms)));
            stat_row(s, "编码均值", text(format_printf("%.1f µs", d.dispatcher.encode_mean_us)));
            stat_row(s, "编码 P99", text(format_printf("%.1f µs", d.dispatcher.encode_p99_us)));
            stat_row(s, "编码最大", text(format_printf("%.1f µs", d.dispatcher.encode_max_us)));
            ImGui::EndTable();
        }
    // ---- 网络（对称 client 的「网络」段：一行一指标，传输计数顺序两端一致）----
        ImGui::SeparatorText("网络");
        if (begin_stat_table("##st_net_all", 112.0f)) {
            const auto total = d.net.transport.total();
            stat_row(s, "服务族", text(d.net.transport.served().to_string()));
            stat_row(s, "实际端口", text(snap.udp_port != 0 ? format_printf("%u", static_cast<unsigned>(snap.udp_port)) : std::string()));
        // 传输计数：与 client 的「网络」段同一组名字、同一顺序。
            stat_row(s, "收包", text(format_printf("%llu", ull(total.rx_packets))));
            stat_row(s, "收字节", text(format_bytes(total.rx_bytes)));
            stat_row(s, "收错误", text(format_printf("%llu", ull(total.rx_errors))),
                tone(total.rx_errors > 0, tone_warn()));
            stat_row(s, "不可达", text(format_printf("%llu", ull(total.rx_unreachable))));
            stat_row(s, "发包", text(format_printf("%llu", ull(total.tx_packets))));
            stat_row(s, "发字节", text(format_bytes(total.tx_bytes)));
            stat_row(s, "发错误", text(format_printf("%llu", ull(total.tx_errors))),
                tone(total.tx_errors > 0, tone_warn()));
            stat_row(s, "发丢弃", text(format_printf("%llu", ull(total.tx_dropped))),
                tone(total.tx_dropped > 0, tone_warn()));
            stat_row(s, "入队失败", text(format_printf("%llu", ull(total.tx_enqueue_failures))));
            stat_row(s, "发送队列深度", text(format_printf("%zu", total.tx_queue_depth)));
        // 接收退避：两个量强相关（退避阶梯的控制变量 + 最近一次错误码）。
            stat_row(s, "接收退避", text(format_printf("连续 %u 次 / 错误码 %d", total.rx_consecutive_errors, total.rx_last_error_code)),
                tone(total.rx_consecutive_errors > 0 || total.rx_last_error_code != 0,
                    tone_warn()));
        // 心跳（服务端是接收方：client→server 唯一包型）。
            stat_row(s, "心跳收", text(format_printf("%llu", ull(d.net.heartbeat_received))));
            stat_row(s, "心跳拒", text(format_printf("%llu", ull(d.net.heartbeat_rejected))));
            stat_row(s, "心跳速率", text(format_rate(r.heartbeat_ps)));
            stat_row(s, "心跳 v4 收", text(format_printf("%llu", ull(d.net.heartbeat_received_v4))));
            stat_row(s, "心跳 v6 收", text(format_printf("%llu", ull(d.net.heartbeat_received_v6))));
            stat_row(s, "心跳 v4 拒", text(format_printf("%llu", ull(d.net.heartbeat_rejected_v4))));
            stat_row(s, "心跳 v6 拒", text(format_printf("%llu", ull(d.net.heartbeat_rejected_v6))));
        // 协议分类。
            stat_row(s, "会话建立", text(format_printf("%llu", ull(d.net.sessions_established))));
            stat_row(s, "会话续命", text(format_printf("%llu", ull(d.net.sessions_refreshed))));
            stat_row(s, "ACK 尝试", text(format_printf("%llu", ull(d.net.heartbeat_ack_attempts))));
            stat_row(s, "格式错误", text(format_printf("%llu", ull(d.net.malformed_datagrams))));
            stat_row(s, "非心跳", text(format_printf("%llu", ull(d.net.non_heartbeat_datagrams))));
            ImGui::EndTable();
        }
    // 未服务的族照样出表（值全是 "-"），标题上标注"未服务"——不拿一句话顶替表体。
        const auto draw_family = [&s, &text, &tone, &ull, live](const char* title,
                                     const char* table_id,
                                     const aqua::net::UdpTransportStats& t, bool served,
                                     double rx_pps, double tx_pps) {
            ImGui::SeparatorText((live && !served)
                    ? (std::string(title) + "（未服务）").c_str()
                    : title);
            if (!begin_stat_table(table_id, 96.0f)) {
                return;
            }
            stat_row(s, "收", text(format_printf("%s 包/秒 / %llu 包 / %s", format_rate(rx_pps).c_str(), ull(t.rx_packets), format_bytes(t.rx_bytes).c_str())));
            stat_row(s, "发", text(format_printf("%s 包/秒 / %llu 包 / %s", format_rate(tx_pps).c_str(), ull(t.tx_packets), format_bytes(t.tx_bytes).c_str())));
            stat_row(s, "错误", text(format_printf("收 %llu / 发 %llu / 不可达 %llu", ull(t.rx_errors), ull(t.tx_errors), ull(t.rx_unreachable))),
                tone(t.rx_errors > 0 || t.tx_errors > 0, tone_warn()));
            stat_row(s, "丢弃", text(format_printf("发送 %llu / 入队失败 %llu", ull(t.tx_dropped), ull(t.tx_enqueue_failures))),
                tone(t.tx_dropped > 0, tone_warn()));
            stat_row(s, "发送队列", text(format_printf("%zu 深度", t.tx_queue_depth)));
            stat_row(s, "接收退避", text(format_printf("连续 %u 次 / 错误码 %d", t.rx_consecutive_errors, t.rx_last_error_code)),
                tone(t.rx_consecutive_errors > 0 || t.rx_last_error_code != 0, tone_warn()));
            ImGui::EndTable();
        };
        draw_family("数据面 IPv4", "##st_net4", d.net.transport.v4, d.net.transport.served_v4,
            r.rx_pps_v4, r.tx_pps_v4);
        draw_family("数据面 IPv6", "##st_net6", d.net.transport.v6, d.net.transport.served_v6,
            r.rx_pps_v6, r.tx_pps_v6);

    // ---- 延迟账本 ----
        ImGui::SeparatorText("延迟账本");
        if (begin_stat_table("##st_ledger", 112.0f)) {
            if (d.ledger.empty()) {
                stat_row(s, "账本", text(std::string()));
            } else {
                for (std::size_t i = 0; i < d.ledger.count(); ++i) {
                    const auto& stage = d.ledger.stages()[i];
                    std::string label = ledger_stage_text(stage.name);
                    if (!stage.counted) {
                        label += "（参考）";
                    }
                    stat_row(s, label.c_str(),
                        text(stage.known ? format_ms(stage.ms) : std::string("未埋点")));
                }
                stat_row(s, "各段之和", text(format_ms(d.ledger.sum_ms())));
                stat_row(s, "总延迟", text(d.ledger.total_measured() ? format_ms(d.ledger.total_ms()) : format_ms(d.ledger.sum_ms()) + "（无独立测量，等于各段之和）"));
                stat_row(s, "未归因", text(format_ms(d.ledger.unaccounted_ms())));
            }
            ImGui::EndTable();
        }
    }

} // namespace server_ui_detail
} // namespace aqua::gui
