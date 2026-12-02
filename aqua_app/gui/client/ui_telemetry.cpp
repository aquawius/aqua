#include "ui_panels.h"

#include "app_style.h"
#include "ui_demo.h"
#include "ui_state.h"
#include "ui_strings.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <format>
#include <string>

// 遥测面板：连接页的下半屏（连接卡片之下，吃满剩余高度）。
//
// 版式（2026-12-02 重设计，同日二轮优化）：
//
//   │ 音频格式 48 kHz / 立体声 / PCM F32LE / 3072 kbps  [统计…] │
//   │ ───────────────────────────────────────────────────────── │
//   │ ┌ 延迟走势 ──────────────────────────┐ ┌ 状态 ──────────┐ │
//   │ │  30 ┤      ╱╲                      │ │ 网络抖动 0.9ms  │ │
//   │ │     │     ╱──╲────── target(琥珀)  │ │ 缺口率  0.00%  │ │
//   │ │  20 ┤────╱────╲─────╱───────────── │ │ 到达速率 270/s │ │
//   │ │     │   ╱ ╱╱  ╲╲──╱  ←健康带(绿)  │ │ 乱序/迟到 0 / 0 │ │
//   │ │  10 ┤──╱─╱────╲╱─────╱── lead(白) │ │ ─────────────── │ │
//   │ │     │ ╱ ╱       ╲──╱               │ │ 欠载   0.00 %  │ │
//   │ │   0 ┤                              │ │ 掩盖         0  │ │
//   │ │     └────────────────────── 现在   │ │ 心跳       正常 │ │
//   │ │  领先 10.5 · 目标 20.0 · 端到端 45  │ │ 播放     运行中 │ │
//   │ │  · 区间 7.2 ~ 13.1                 │ │                 │ │
//   │ └───────────────────────────────────┘ └─────────────────┘ │
//
// 设计动机（用户 2026-12-02 反馈）：
//   · 旧版画 water_level = lead/target 恒 ≈ 100%（稳态零信息量）；
//   · 旧版用「槽」做单位，与产品毫秒口径脱节。
// 二轮优化（用户实机截图反馈）：
//   · 目标线改琥珀色 2px 实线（旧版虚线太暗，lead≈target 时看不清基准）；
//   · 加绿色健康带（target×[0.3,1.5]），lead 在带内一眼判断安全；
//   · 汇总行加 60s 窗口 min~max（不看图也知道波动幅度）；
//   · 右卡去掉「网络/音频」分节文字，改组间粗分隔线。
// 数据直接来自 diagnostics 快照（ClientDiagnosticsSnapshot），与设置→统计同源。
//
// 两张卡都是自绘（不提交 item），与旧版同理。

namespace aqua::gui {
namespace {

// 60 秒历史：500ms 一拍 = 120 点。会话层的发布节拍正是 500ms。
constexpr int kTrendPoints = 120;

// 面板派生缓存（丢了只是重画，不属于 UiState）。
struct TelemetryState {
    float lead[kTrendPoints] = { };
    float target[kTrendPoints] = { };
    int count = 0;   // 已采样的点数（≤ kTrendPoints）
    int head = 0;    // 下一个写入位置
    std::uint64_t last_seq = 0;
    double last_sample = -1.0e9;
    UiPhase last_phase = UiPhase::Idle;

    // 累计值差分环（60s 新增计数：遥测面板显示增量，统计页仍看累计）。
    float recovery_delta[kTrendPoints] = { };  // reanchor + drop + resync + plc_fail + decode_fail
    float conceal_delta[kTrendPoints] = { };   // plc_slots + fill_slots
    float reorder_delta[kTrendPoints] = { };
    float late_delta[kTrendPoints] = { };
    std::uint64_t prev_recovery = 0;
    std::uint64_t prev_conceal = 0;
    std::uint64_t prev_reorder = 0;
    std::uint64_t prev_late = 0;
    bool has_prev = false;
};

TelemetryState& telemetry_state()
{
    static TelemetryState state;
    return state;
}

void push_point(TelemetryState& v, float lead_ms, float target_ms,
    std::uint64_t recovery, std::uint64_t conceal,
    std::uint64_t reorder, std::uint64_t late)
{
    v.lead[v.head] = lead_ms;
    v.target[v.head] = target_ms;

    // 累计值差分（归零/回绕时取当前值本身 = 归零后新增）
    if (v.has_prev) {
        v.recovery_delta[v.head] = static_cast<float>(
            (recovery >= v.prev_recovery) ? (recovery - v.prev_recovery) : recovery);
        v.conceal_delta[v.head] = static_cast<float>(
            (conceal >= v.prev_conceal) ? (conceal - v.prev_conceal) : conceal);
        v.reorder_delta[v.head] = static_cast<float>(
            (reorder >= v.prev_reorder) ? (reorder - v.prev_reorder) : reorder);
        v.late_delta[v.head] = static_cast<float>(
            (late >= v.prev_late) ? (late - v.prev_late) : late);
    } else {
        v.recovery_delta[v.head] = 0.0f;
        v.conceal_delta[v.head] = 0.0f;
        v.reorder_delta[v.head] = 0.0f;
        v.late_delta[v.head] = 0.0f;
    }
    v.prev_recovery = recovery;
    v.prev_conceal = conceal;
    v.prev_reorder = reorder;
    v.prev_late = late;
    v.has_prev = true;

    v.head = (v.head + 1) % kTrendPoints;
    if (v.count < kTrendPoints) {
        ++v.count;
    }
}

float lead_at(const TelemetryState& v, int i)
{
    const int start = (v.head - v.count + kTrendPoints) % kTrendPoints;
    return v.lead[(start + i) % kTrendPoints];
}

float target_at(const TelemetryState& v, int i)
{
    const int start = (v.head - v.count + kTrendPoints) % kTrendPoints;
    return v.target[(start + i) % kTrendPoints];
}

// 从差分环取第 i 个采样点的增量。
float delta_at(const float* ring, const TelemetryState& v, int i)
{
    const int start = (v.head - v.count + kTrendPoints) % kTrendPoints;
    return ring[(start + i) % kTrendPoints];
}

// 60s 窗口内的累计增量。
float window_sum(const float* ring, const TelemetryState& v)
{
    float total = 0.0f;
    for (int i = 0; i < v.count; ++i) {
        total += delta_at(ring, v, i);
    }
    return total;
}

// ---- 绘制原语（与旧版共用）----

float rule_item_height(float pad)
{
    return 1.0f + pad * 2.0f;
}

void section_rule(float pad)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + pad + 0.5f),
        ImVec2(p.x + w, p.y + pad + 0.5f), ImGui::GetColorU32(ImGuiCol_Separator), 1.0f);
    ImGui::Dummy(ImVec2(w, rule_item_height(pad)));
}

void dashed_hline(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, float dash, float gap)
{
    for (float x = a.x; x < b.x; x += dash + gap) {
        dl->AddLine(ImVec2(x, a.y), ImVec2(std::min(x + dash, b.x), a.y), col, 1.0f);
    }
}

void begin_card(ImVec2 p0, ImVec2 p1, float rounding)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ImGuiCol_FrameBg, 0.30f), rounding);
    dl->AddRect(p0, p1, ImGui::GetColorU32(ImGuiCol_Border), rounding);
}

// ---- 健康色 ----

ImVec4 lead_color(float lead_ms, float target_ms)
{
    if (lead_ms < 3.0f) {
        return semantic_error();
    }
    if (target_ms > 0.0f && lead_ms < target_ms * 0.3f) {
        return semantic_warn();
    }
    return ImGui::GetStyleColorVec4(ImGuiCol_Text);
}

// ---- Y 轴自动量程 ----

float nice_y_max(float data_max)
{
    if (data_max <= 0.0f) {
        return 15.0f;
    }
    const float raw = data_max * 1.15f;
    if (raw <= 15.0f) return 15.0f;
    if (raw <= 25.0f) return 25.0f;
    if (raw <= 40.0f) return 40.0f;
    if (raw <= 60.0f) return 60.0f;
    return std::ceil(raw / 25.0f) * 25.0f;
}

float nice_tick_step(float y_max)
{
    const float raw = y_max / 4.0f;
    if (raw <= 2.0f) return 2.0f;
    if (raw <= 5.0f) return 5.0f;
    if (raw <= 10.0f) return 10.0f;
    if (raw <= 20.0f) return 20.0f;
    return 50.0f;
}

// ---- 左卡：延迟走势 ----
// lead_ms + target_ms 双线图，Y 轴毫秒自动量程。底部汇总行显示当前值。

void draw_latency_summary(ImDrawList* dl, const UiState& s,
    float left, float right, float y,
    const char* lead_val, const char* target_val, const char* e2e_val,
    const char* range_label, const char* range_val);

void draw_latency_card(const TelemetryState& v, UiState& s, ImVec2 p0, ImVec2 size, float k,
    const char* empty_hint)
{
    if (size.x < 160.0f * k || size.y < 80.0f * k) {
        return;
    }
    const ImGuiStyle& st = ImGui::GetStyle();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 b1(p0.x + size.x, p0.y + size.y);
    const float text_h = ImGui::GetTextLineHeight();
    const float pad = 9.0f * k;
    const float inner_l = p0.x + 1.0f + pad;
    const float inner_r = b1.x - 1.0f - pad;
    const float inner_t = p0.y + 1.0f + pad;

    begin_card(p0, b1, s.appearance.rounding);

    // ---- 标题行 ----
    dl->AddText(ImVec2(inner_l, inner_t), ImGui::GetColorU32(ImGuiCol_Text),
        ui_text(UiStringId::TelemetryBufferTitle).data());

    // ---- 汇总行预留（卡片底部一行：领先 / 目标 / 端到端）----
    const float summary_y = b1.y - 1.0f - pad - text_h;

    // ---- 图表区 ----
    const float chart_top = inner_t + text_h + 6.0f * k;
    const float chart_bottom = summary_y - 4.0f * k;
    // 纵轴标签占宽（最大刻度可能到 3 位数，如 "250"）。
    const float y_label_w = ImGui::CalcTextSize("000").x + st.ItemInnerSpacing.x * 2.0f;
    const ImVec2 g0(inner_l + y_label_w, chart_top + text_h * 0.5f);
    const ImVec2 g1(inner_r, chart_bottom - text_h); // 底部留一行给横轴说明
    const float ph = g1.y - g0.y;
    const float pw = g1.x - g0.x;
    if (pw < 40.0f || ph < 24.0f) {
        return;
    }

    // ---- Y 轴量程 ----
    float data_max = 0.0f;
    for (int i = 0; i < v.count; ++i) {
        data_max = std::max(data_max, std::max(lead_at(v, i), target_at(v, i)));
    }
    const float y_max = nice_y_max(data_max);
    const float tick_step = nice_tick_step(y_max);

    // ---- 网格 ----
    const ImU32 grid = ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.14f);
    for (float tv = 0.0f; tv <= y_max + 0.1f; tv += tick_step) {
        const float y = g1.y - ph * (tv / y_max);
        dl->AddLine(ImVec2(g0.x, y), ImVec2(g1.x, y), grid, 1.0f);
        char label[16];
        std::snprintf(label, sizeof(label), "%.0f", tv);
        dl->AddText(ImVec2(g0.x - st.ItemInnerSpacing.x - ImGui::CalcTextSize(label).x,
            y - text_h * 0.5f), ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.85f), label);
    }
    for (int i = 1; i < 4; ++i) {
        const float x = g0.x + pw * 0.25f * static_cast<float>(i);
        dl->AddLine(ImVec2(x, g0.y), ImVec2(x, g1.y), grid, 1.0f);
    }

    // ---- 横轴说明 ----
    const ImU32 dim = ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.85f);
    const float span_s = static_cast<float>(std::max(v.count - 1, 1)) * 0.5f;
    const float shown_span = (v.count >= 2) ? span_s : 60.0f;
    char span_text[24];
    std::snprintf(span_text, sizeof(span_text),
        (shown_span < 9.95f) ? "-%.1f s" : "-%.0f s", shown_span);
    const float axis_y = g1.y + 2.0f * k;
    dl->AddText(ImVec2(g0.x + 2.0f * k, axis_y), dim, span_text);
    const char* now_text = ui_text(UiStringId::TelemetryNow).data();
    dl->AddText(ImVec2(g1.x - ImGui::CalcTextSize(now_text).x, axis_y), dim, now_text);

    // ---- 无数据 ----
    if (v.count < 2) {
        const ImVec2 ts = ImGui::CalcTextSize(empty_hint);
        dl->AddText(ImVec2(g0.x + (pw - ts.x) * 0.5f, g0.y + (ph - ts.y) * 0.5f),
            ImGui::GetColorU32(ImGuiCol_TextDisabled), empty_hint);
        // 汇总行占位
        draw_latency_summary(dl, s, inner_l, inner_r, summary_y, "-", "-", "-",
            ui_text(UiStringId::TelemetryRange).data(), "-");
        return;
    }

    // ---- 数据折线 ----
    const float step = pw / static_cast<float>(v.count - 1);
    ImVec2 lead_line[kTrendPoints];
    ImVec2 target_line[kTrendPoints];
    for (int i = 0; i < v.count; ++i) {
        const float x = g1.x - step * static_cast<float>(v.count - 1 - i);
        lead_line[i] = ImVec2(x, g1.y - ph * std::clamp(lead_at(v, i) / y_max, 0.0f, 1.0f));
        target_line[i] = ImVec2(x, g1.y - ph * std::clamp(target_at(v, i) / y_max, 0.0f, 1.0f));
    }

    // 健康带（target × [0.3, 1.5]：lead 在带内即安全）
    if (v.count >= 2) {
        const ImU32 band = ImGui::GetColorU32(ImVec4(0.35f, 0.72f, 0.42f, 0.07f));
        dl->PushClipRect(g0, g1, true);
        const ImDrawListFlags saved_flags = dl->Flags;
        dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
        for (int i = 0; i + 1 < v.count; ++i) {
            const float x0 = target_line[i].x;
            const float x1 = target_line[i + 1].x;
            const float hi0 = g1.y - ph * std::clamp(target_at(v, i) * 1.5f / y_max, 0.0f, 1.0f);
            const float lo0 = g1.y - ph * std::clamp(target_at(v, i) * 0.3f / y_max, 0.0f, 1.0f);
            const float hi1 = g1.y - ph * std::clamp(target_at(v, i + 1) * 1.5f / y_max, 0.0f, 1.0f);
            const float lo1 = g1.y - ph * std::clamp(target_at(v, i + 1) * 0.3f / y_max, 0.0f, 1.0f);
            dl->AddQuadFilled(ImVec2(x0, hi0), ImVec2(x1, hi1),
                ImVec2(x1, lo1), ImVec2(x0, lo0), band);
        }
        dl->Flags = saved_flags;
        dl->PopClipRect();
    }

    // 目标线（实线 2px，琥珀色——与 lead 白线明确区分）
    {
        const ImU32 tgt_col = ImGui::GetColorU32(ImVec4(0.95f, 0.65f, 0.25f, 0.80f));
        dl->PushClipRect(g0, g1, true);
        dl->AddPolyline(target_line, v.count, tgt_col, ImDrawFlags_None, 2.0f);
        dl->PopClipRect();
    }

    // 领先线（实线 + 填充，健康色）
    {
        const ImVec4 c = lead_color(lead_at(v, v.count - 1), target_at(v, v.count - 1));
        const ImU32 col = ImGui::GetColorU32(c);
        const ImU32 fill = ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, 0.16f));

        dl->PushClipRect(g0, g1, true);
        if (v.count >= 12) {
            const ImDrawListFlags saved_flags = dl->Flags;
            dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
            for (int i = 0; i + 1 < v.count; ++i) {
                const ImVec2& a = lead_line[i];
                const ImVec2& b = lead_line[i + 1];
                dl->AddQuadFilled(a, b, ImVec2(b.x, g1.y), ImVec2(a.x, g1.y), fill);
            }
            dl->Flags = saved_flags;
        }
        dl->AddPolyline(lead_line, v.count, col, ImDrawFlags_None, 1.5f);
        if (v.count <= 12) {
            for (int i = 0; i < v.count; ++i) {
                dl->AddCircleFilled(lead_line[i], 2.5f * k, col, 8);
            }
        }
        dl->AddCircleFilled(lead_line[v.count - 1], 3.0f * k, col);
        dl->PopClipRect();
    }

    // ---- 汇总行 ----
    {
        std::string lead_val, target_val, e2e_val, range_val;
        // 60s 窗口内 lead 的 min~max
        float lead_min = 1.0e9f, lead_max = -1.0e9f;
        for (int i = 0; i < v.count; ++i) {
            const float lv = lead_at(v, i);
            lead_min = std::min(lead_min, lv);
            lead_max = std::max(lead_max, lv);
        }
        if (s.demo) {
            double d[6];
            fill_demo_tiles(d);
            lead_val = format_printf("%.1f", d[1]);
            target_val = format_printf("%.1f", d[2]);
            e2e_val = format_printf("%.1f", d[1] + 35.0);
        } else if (s.phase == UiPhase::Connected && s.session.live) {
            lead_val = format_printf("%.1f", s.session.lead_ms);
            target_val = format_printf("%.1f", s.session.target_ms);
            e2e_val = format_printf("%.1f", s.session.diag.playout.e2e_ms);
        } else {
            lead_val = "-";
            target_val = "-";
            e2e_val = "-";
        }
        if (v.count >= 2) {
            range_val = format_printf("%.1f~%.1f", lead_min, lead_max);
        } else {
            range_val = "-";
        }
        draw_latency_summary(dl, s, inner_l, inner_r, summary_y,
            lead_val.c_str(), target_val.c_str(), e2e_val.c_str(),
            ui_text(UiStringId::TelemetryRange).data(), range_val.c_str());
    }
}

// 汇总行：领先 X · 目标 Y · 端到端 Z · 区间 [min ~ max]（等宽数值，标签正常字体）。
void draw_latency_summary(ImDrawList* dl, const UiState& s,
    float left, float right, float y,
    const char* lead_val, const char* target_val, const char* e2e_val,
    const char* range_label, const char* range_val)
{
    const float text_h = ImGui::GetTextLineHeight();
    const ImU32 dim = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImU32 normal = ImGui::GetColorU32(ImGuiCol_Text);
    const float mono = mono_size(s);

    struct Item {
        const char* label;
        const char* value;
    };
    const Item items[4] = {
        { metric_label(MetricId::Lead), lead_val },
        { metric_label(MetricId::Target), target_val },
        { ui_text(UiStringId::TelemetryE2e).data(), e2e_val },
        { range_label, range_val },
    };
    const int item_count = (range_label != nullptr) ? 4 : 3;

    dl->PushClipRect(ImVec2(left, y - 1.0f), ImVec2(right, y + text_h + 1.0f), true);
    float x = left;
    for (int i = 0; i < item_count; ++i) {
        if (i > 0) {
            dl->AddText(ImVec2(x, y), dim, " \xc2\xb7 ");  // ·
            x += ImGui::CalcTextSize(" \xc2\xb7 ").x;
        }
        dl->AddText(ImVec2(x, y), dim, items[i].label);
        x += ImGui::CalcTextSize(items[i].label).x + ImGui::GetStyle().ItemInnerSpacing.x;
        dl->AddText(s.font_mono, mono, ImVec2(x, y + mono_baseline_dy(s)), normal, items[i].value);
        ImGui::PushFont(s.font_mono, mono);
        x += ImGui::CalcTextSize(items[i].value).x;
        ImGui::PopFont();
    }
    dl->PopClipRect();
}

// ---- 右卡：状态 ----
// 前 4 行 = 网络指标（原因），后 4 行 = 音频指标（后果），组间视觉分隔。
// 取值/健康色全走 metric_text / metric_color（口径在 ui_metrics.cpp 的 kMetricSpecs），
// 本文件零 CJK 字面量（ui_strings 契约要求）。

void draw_status_card(UiState& s, ImVec2 p0, ImVec2 size, float k)
{
    if (size.x < 120.0f * k || size.y < 80.0f * k) {
        return;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 b1(p0.x + size.x, p0.y + size.y);
    const float text_h = ImGui::GetTextLineHeight();
    const float pad = 9.0f * k;
    const float inner_l = p0.x + 1.0f + pad;
    const float inner_r = b1.x - 1.0f - pad;
    const float inner_t = p0.y + 1.0f + pad;
    const float inner_b = b1.y - 1.0f - pad;

    begin_card(p0, b1, s.appearance.rounding);

    dl->AddText(ImVec2(inner_l, inner_t), ImGui::GetColorU32(ImGuiCol_Text),
        ui_text(UiStringId::TelemetryLinkTitle).data());

    // ---- 行数据 ----
    // Glitches / ReorderLate 是累计计数器（统计页看累计），遥测面板只看 60s
    // 新增——否则一旦非零就永久红，颜色丧失信息量。其余行走 metric_* 口径表。
    struct Row {
        const char* label;
        std::string value;
        ImVec4 color;
        const char* tooltip;
    };
    const MetricId data_ids[] = {
        MetricId::Jitter,
        MetricId::Gap,
        MetricId::RxRate,
        MetricId::ReorderLate,
        MetricId::Underrun,
        MetricId::Glitches,
        MetricId::Heartbeat,
        MetricId::Playback,
    };
    constexpr int kRows = static_cast<int>(sizeof(data_ids) / sizeof(data_ids[0]));
    constexpr int kGroupBreak = 4; // 前 4 行网络，后 4 行音频

    // 60s 滑窗新增（累计值差分环在 TelemetryState）
    const TelemetryState& tv = telemetry_state();
    const float rec60 = window_sum(tv.recovery_delta, tv);
    const float con60 = window_sum(tv.conceal_delta, tv);
    const float reo60 = window_sum(tv.reorder_delta, tv);
    const float lat60 = window_sum(tv.late_delta, tv);
    const ImVec4 normal_c = ImGui::GetStyleColorVec4(ImGuiCol_Text);

    Row rows[kRows];
    for (int i = 0; i < kRows; ++i) {
        if (data_ids[i] == MetricId::Glitches) {
            // 恢复事件(重锚/丢帧/重同步/掩盖失败) / 掩盖槽(PLC/fill)，60s 新增
            ImVec4 c = normal_c;
            if (rec60 > 0.5f) {
                c = semantic_error();
            } else if (con60 >= 2.5f) {
                c = semantic_error();
            } else if (con60 > 0.5f) {
                c = semantic_warn();
            }
            rows[i] = { metric_label(data_ids[i]),
                format_printf("%.0f / %.0f", rec60, con60), c, metric_desc(data_ids[i]) };
        } else if (data_ids[i] == MetricId::ReorderLate) {
            // 乱序包 / 迟到包，60s 新增
            ImVec4 c = normal_c;
            if (lat60 > 0.5f) {
                c = semantic_error();
            } else if (reo60 > 0.5f) {
                c = semantic_warn();
            }
            rows[i] = { metric_label(data_ids[i]),
                format_printf("%.0f / %.0f", reo60, lat60), c, metric_desc(data_ids[i]) };
        } else {
            rows[i] = { metric_label(data_ids[i]), metric_text(s, data_ids[i]),
                metric_color(s, data_ids[i]), metric_desc(data_ids[i]) };
        }
    }

    // ---- 布局：组间多一个间隙 ----
    const float rows_top = inner_t + text_h + 6.0f * k;
    const float avail_h = inner_b - rows_top;
    const float group_gap = text_h * 0.55f;
    float row_h = (avail_h - group_gap) / kRows;
    if (row_h < text_h) {
        return;
    }

    const ImU32 dim = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImU32 hair = ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.12f);
    const ImU32 group_line = ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.30f);
    const float mono = mono_size(s);
    const float value_dy = mono_baseline_dy(s);

    dl->PushClipRect(ImVec2(p0.x + 1.0f, p0.y + 1.0f), ImVec2(b1.x - 1.0f, b1.y - 1.0f), true);
    for (int i = 0; i < kRows; ++i) {
        const Row& r = rows[i];
        // 组间加间隙
        const float y_off = (i >= kGroupBreak) ? group_gap : 0.0f;
        const float row_top = rows_top + row_h * static_cast<float>(i) + y_off;
        const float text_y = row_top + (row_h - text_h) * 0.5f;

        // 分隔线
        if (i > 0) {
            const float sep_y = row_top - ((i == kGroupBreak) ? group_gap * 0.5f : 0.0f);
            if (i == kGroupBreak) {
                // 组间分隔：更粗更明显
                dl->AddLine(ImVec2(inner_l, sep_y), ImVec2(inner_r, sep_y), group_line, 1.5f);
            } else {
                dl->AddLine(ImVec2(inner_l, sep_y), ImVec2(inner_r, sep_y), hair, 1.0f);
            }
        }

        // 标签 + 值
        dl->AddText(ImVec2(inner_l, text_y), dim, r.label);

        ImGui::PushFont(s.font_mono, mono);
        const float value_w = ImGui::CalcTextSize(r.value.c_str()).x;
        ImGui::PopFont();
        dl->AddText(s.font_mono, mono,
            ImVec2(inner_r - value_w, text_y + value_dy),
            ImGui::GetColorU32(r.color), r.value.c_str());

        if (r.tooltip != nullptr) {
            ImGui::SetCursorScreenPos(ImVec2(inner_l, row_top));
            ImGui::PushID(i);
            ImGui::InvisibleButton("##status_row", ImVec2(std::max(inner_r - inner_l, 1.0f), row_h));
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", r.tooltip);
            }
            ImGui::PopID();
        }
    }
    dl->PopClipRect();
}

// 右卡宽度：内边距 + 最长标签 + 间隔 + 12 个等宽字符。
float status_card_width(const UiState& s, float k)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    float label_w = 0.0f;
    const MetricId ids[] = {
        MetricId::Jitter, MetricId::Gap, MetricId::RxRate, MetricId::ReorderLate,
        MetricId::Underrun, MetricId::Glitches, MetricId::Heartbeat, MetricId::Playback,
    };
    for (MetricId id : ids) {
        label_w = std::max(label_w, ImGui::CalcTextSize(metric_label(id)).x);
    }

    ImGui::PushFont(s.font_mono, mono_size(s));
    const float digit_w = ImGui::CalcTextSize("0").x;
    ImGui::PopFont();
    return 2.0f + 2.0f * 9.0f * k + label_w + st.ItemInnerSpacing.x * 2.0f + digit_w * 12.0f;
}

// ---- 音频格式行（面板第一行；保留旧版实现）----

std::string compact_format(const UiState& s)
{
    int sr = s.session.sample_rate;
    int ch = s.session.channels;
    int kbps = s.session.bitrate_kbps;
    std::string codec = s.session.codec;
    std::string encoding = s.session.encoding;
    if (s.demo) {
        const DemoFormat demo = demo_format();
        sr = demo.sample_rate;
        ch = demo.channels;
        kbps = demo.bitrate_kbps;
        codec = demo.codec;
        encoding = demo.encoding;
    }
    char buf[128];
    char rate[32];
    if (sr > 0 && sr % 1000 == 0) {
        std::snprintf(rate, sizeof(rate), "%d kHz", sr / 1000);
    } else if (sr > 0) {
        std::snprintf(rate, sizeof(rate), "%.1f kHz", static_cast<double>(sr) / 1000.0);
    } else {
        std::snprintf(rate, sizeof(rate), "-");
    }
    std::snprintf(buf, sizeof(buf), "%s / %s / %dch%s%s", codec.c_str(), rate, ch,
        encoding.empty() ? "" : " / ", encoding.empty() ? "" : encoding.c_str());
    std::string text = buf;
    if (kbps > 0) {
        std::snprintf(buf, sizeof(buf), " / %d kbps", kbps);
        text += buf;
    }
    return text;
}

void draw_format_row(UiState& s)
{
    const std::string full = s.demo ? std::string(demo_format().summary) : s.session.audio_format;

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled(ui_text(UiStringId::TelemetryFormatTitle).data());
    const ImGuiStyle& st = ImGui::GetStyle();
    const float value_x = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 14.0f;

    const char* entry = ui_text(UiStringId::MenuStats).data();
    const float entry_w = ImGui::CalcTextSize(entry).x + st.FramePadding.x * 2.0f;
    const float entry_x = ImGui::GetWindowContentRegionMax().x - entry_w;
    const float avail = entry_x - value_x - st.ItemSpacing.x * 2.0f;

    const auto mono_w = [&](const std::string& text) {
        ImGui::PushFont(s.font_mono, mono_size(s));
        const float w = ImGui::CalcTextSize(text.c_str()).x;
        ImGui::PopFont();
        return w;
    };

    std::string text = full;
    if (full.empty()) {
        text.clear();
    } else if (mono_w(full) > avail) {
        const std::string compact = compact_format(s);
        text = (mono_w(compact) <= avail) ? compact : full;
    }

    ImGui::SameLine(value_x);
    if (text.empty()) {
        ImGui::TextDisabled("—");
    } else {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + mono_baseline_dy(s));
        const bool clip_value = mono_w(text) > avail;
        if (clip_value) {
            const float top = ImGui::GetCursorScreenPos().y + st.FramePadding.y;
            const float right = ImGui::GetWindowPos().x + entry_x - st.ItemSpacing.x;
            ImGui::PushClipRect(ImVec2(0.0f, top - 2.0f),
                ImVec2(right, top + ImGui::GetTextLineHeight() + 2.0f), true);
        }
        ImGui::PushFont(s.font_mono, mono_size(s));
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopFont();
        if (clip_value) {
            ImGui::PopClipRect();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", std::vformat(ui_text(UiStringId::TelemetryFormatTooltip),
                std::make_format_args(full)).c_str());
        }
    }

    ImGui::SameLine(entry_x);
    if (ImGui::Button(entry)) {
        s.settings_tab = kSettingsStats;
        s.show_settings = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", ui_text(UiStringId::TelemetryStatsTooltip).data());
    }
}

} // namespace

void draw_telemetry_panel(UiState& s)
{
    TelemetryState& view = telemetry_state();
    const bool connected = (s.phase == UiPhase::Connected);

    // 阶段迁移清历史
    if (s.phase != view.last_phase) {
        view.count = 0;
        view.head = 0;
        view.last_seq = 0;
        view.last_sample = -1.0e9;
        view.has_prev = false;
        view.prev_recovery = 0;
        view.prev_conceal = 0;
        view.prev_reorder = 0;
        view.prev_late = 0;
        if (connected && s.demo) {
            const double now = ImGui::GetTime();
            for (int i = kTrendPoints - 1; i >= 0; --i) {
                double d[6];
                fill_demo_tiles_at(now - static_cast<double>(i) * 0.5, d);
                push_point(view, static_cast<float>(d[1]), static_cast<float>(d[2]),
                    0, 0, 0, 0);
            }
        }
        view.last_phase = s.phase;
    }

    // 采样
    if (connected) {
        bool fresh = false;
        if (s.demo) {
            const double now = ImGui::GetTime();
            if (now - view.last_sample >= 0.5) {
                view.last_sample = now;
                fresh = true;
            }
        } else if (s.session.live && s.session.snapshot_seq != view.last_seq) {
            view.last_seq = s.session.snapshot_seq;
            fresh = true;
        }
        if (fresh) {
            float lead_ms = static_cast<float>(s.session.lead_ms);
            float target_ms = static_cast<float>(s.session.target_ms);
            std::uint64_t recovery = 0, conceal = 0, reorder = 0, late = 0;
            if (s.demo) {
                double d[6];
                fill_demo_tiles(d);
                lead_ms = static_cast<float>(d[1]);
                target_ms = static_cast<float>(d[2]);
            } else if (s.session.live) {
                const auto& po = s.session.diag.playout;
                const auto& dn = s.session.diag.net;
                recovery = po.reanchor_count + po.drop_events + po.resync_events
                    + po.plc_fail_slots + po.decode_fail_slots;
                conceal = po.plc_slots + po.fill_slots;
                reorder = dn.estimator_reordered_packets;
                late = dn.estimator_late_packets;
            }
            push_point(view, lead_ms, target_ms, recovery, conceal, reorder, late);
        }
    }

    if (!ImGui::BeginChild("##telemetry", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
        ImGui::EndChild();
        return;
    }

    const float k = (s.dpi_scale > 0.0f) ? s.dpi_scale : 1.0f;
    const ImGuiStyle& st = ImGui::GetStyle();
    const float pad = 3.0f * k;

    draw_format_row(s);
    section_rule(pad);

    // ---- 两张并排卡 ----
    const ImVec2 row_at = ImGui::GetCursorScreenPos();
    const float panel_bottom = ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMax().y;
    const float body_h = std::max(panel_bottom - row_at.y, 150.0f * k);
    const float total_w = ImGui::GetContentRegionAvail().x;
    const float gap = st.ItemSpacing.x;
    const float side_w = std::min(status_card_width(s, k),
        std::max(total_w - gap - 240.0f * k, 120.0f * k));
    const float buffer_w = std::max(total_w - gap - side_w, 160.0f * k);

    const char* empty_hint = ui_text(UiStringId::TelemetryEmptyWait).data();
    switch (s.phase) {
    case UiPhase::Idle:
        empty_hint = ui_text(UiStringId::TelemetryEmptyIdle).data();
        break;
    case UiPhase::Connecting:
        empty_hint = ui_text(UiStringId::TelemetryEmptyConnecting).data();
        break;
    case UiPhase::Reconnecting:
        empty_hint = ui_text(UiStringId::TelemetryEmptyReconnecting).data();
        break;
    case UiPhase::Disconnecting:
        empty_hint = ui_text(UiStringId::TelemetryEmptyDisconnecting).data();
        break;
    case UiPhase::Failed:
        empty_hint = ui_text(UiStringId::TelemetryEmptyFailed).data();
        break;
    case UiPhase::Connected:
    default:
        break;
    }

    draw_latency_card(view, s, row_at, ImVec2(buffer_w, body_h), k, empty_hint);
    draw_status_card(s, ImVec2(row_at.x + buffer_w + gap, row_at.y),
        ImVec2(total_w - gap - buffer_w, body_h), k);

    ImGui::SetCursorScreenPos(row_at);
    ImGui::Dummy(ImVec2(total_w, body_h));

    ImGui::EndChild();
}

} // namespace aqua::gui
