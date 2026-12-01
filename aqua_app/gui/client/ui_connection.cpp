#include "ui_panels.h"

#include "client_session.h"
#include "app_style.h"
#include "playout_presets.h"
#include "log_buffer.h"
#include "ui_layout.h"
#include "ui_main.h"
#include "ui_state.h"

#include <aqua/audio/devices/audio_device_manager.h>
#include <aqua/logger/logger.h>
#include <aqua/runtime/client_runtime.h>

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace aqua::gui {
namespace {

// 播放设备 / 网络预设 / 指标条的数据源分别见 DeviceCache（本文件）、
// playout_presets.*（预设表与详细参数）、ui_metrics.cpp（指标口径）。

// ---- 播放设备下拉的数据源 ----
// 设备 ID 跨会话不稳定（WASAPI endpoint id 每次运行可能变），列表只作当期选择、
// 不持久化；index 0 固定"系统默认（跟随）"。每 5s 刷新一次（设备枚举自带 COM
// 初始化、任意线程可调；这里就在 UI 线程做，频次很低）。
// ids 与 names 一一对应：names 给下拉显示，ids 给连接配置（AudioRoute::pin）。
    struct DeviceCache {
        std::unique_ptr<aqua::audio::AudioDeviceManager> manager;
    // 首帧就有占位项：枚举被挪到 Present 之后（见 main.cpp 的说明），第一帧绘制
    // 时列表还是空的，下拉框的下标访问必须有东西可指。
        std::vector<std::string> names { "系统默认（跟随）" };
        std::vector<aqua::audio::AudioDeviceId> ids { aqua::audio::AudioDeviceId { } };
        bool platform_supported = true;
    // 枚举失败不能伪装成“设备全没了”：保留上次成功快照与用户选择，只报告错误。
        std::string enumeration_error;
        double last_error_log_at = -1000.0;
        double last_refresh = -1000.0;
    // 上一次推给 core 的 id 集合（热插拔检测；不含 index 0 的"系统默认"占位）。
    // has_notified = false 时只记基线、不推送——否则首次枚举就会被当成"变化"。
        std::vector<std::string> notified_ids;
        bool has_notified = false;
    };

    bool refresh_devices(DeviceCache& cache)
    {
        const double now = ImGui::GetTime();
    // 5 s：设备枚举走 COM + WASAPI endpoint 遍历，本身不是零成本（每次都是几十个
    // 属性的跨进程查询），2 s 一次在空闲界面上就是可测的周期性尖峰。插拔设备的
    // 感知延迟从 2 s 变成 5 s 没有实际影响。
        if (now - cache.last_refresh < 5.0) {
            return false;
        }
        cache.last_refresh = now;

        try {
            if (cache.manager == nullptr) {
                cache.manager = aqua::audio::create_device_manager();
            }
            if (cache.manager == nullptr) {
                cache.platform_supported = false;
                cache.enumeration_error.clear();
                return false;
            }
            std::vector<std::string> names { "系统默认（跟随）" };
            std::vector<aqua::audio::AudioDeviceId> ids { aqua::audio::AudioDeviceId { } };
            for (const aqua::audio::AudioDevice& dev : cache.manager->enumerate(aqua::audio::AudioDeviceDirection::OUTPUT)) {
                names.push_back(dev.name);
                ids.push_back(dev.id);
            }
        // 只有完整成功才替换快照；失败路径不得清空列表或用户选择。
            cache.names = std::move(names);
            cache.ids = std::move(ids);
            cache.platform_supported = true;
            cache.enumeration_error.clear();
            return true;
        } catch (const std::exception& e) {
        // 设备后端可能抛 Windows system_error（ACP what()）；UI 与运行日志
        // 必须拿到同一份 UTF-8，不能在这里把原始窄字符直接塞进 ImGui/buffer。
            const std::string message = aqua::format_exception_message(e);
            cache.enumeration_error = message;
            if (now - cache.last_error_log_at >= 5.0) {
                cache.last_error_log_at = now;
                log_buffer().append(kLogWarn,
                    std::string("audio device enumeration failed; keeping last snapshot: ")
                        + message);
            }
            return false;
        }
    }

// ---- 连接面板的 UI 线程私有状态 ----
// 派生/缓存性质，不属于 UiState（丢了重建即可）。集中具名放这里，而不是散落
// 成函数内 static——接线的人改这个文件时能一眼看全本面板的全部隐藏状态。
    struct ConnectionPanelState {
        DeviceCache devices;
    };

    ConnectionPanelState& conn_panel_state()
    {
        static ConnectionPanelState state;
        return state;
    }

// ---- 从 UI 状态组装一次连接配置 ----
// 端口解析在这里，端点自洽性交给 core 的 validate_client_endpoint——通配地址、
// v4/v6 族不匹配这类判定只有 core 有权威口径（CLI 也只做消息转译，不另写一套）。
// 失败返回 false 并给出可直接展示给用户的原因。
    bool build_session_config(const UiState& s, const DeviceCache& devices,
        SessionConfig& out, std::string& error)
    {
        char* end = nullptr;
        const long server_port = std::strtol(s.server_port, &end, 10);
        if (end == s.server_port || *end != '\0' || server_port <= 0 || server_port > 65535) {
            error = "控制端口非法（应为 1–65535）";
            return false;
        }
        out.server_ip = s.server_ip;
        out.server_port = static_cast<std::uint16_t>(server_port);
        out.client_name = s.client_name;

        out.udp_force_port.reset();
        if (s.udp_port[0] != '\0') {
            const long udp_port = std::strtol(s.udp_port, &end, 10);
            if (end == s.udp_port || *end != '\0' || udp_port <= 0 || udp_port > 65535) {
                error = "UDP 端口非法（留空表示跟随服务端，或 1–65535）";
                return false;
            }
            out.udp_force_port = static_cast<std::uint16_t>(udp_port);
        }

        aqua::runtime::ClientRuntimeConfig probe; // 只为跑 core 的两条校验，不用于连接
        probe.server_ip = out.server_ip;
        probe.server_port = out.server_port;
        if (auto why = aqua::runtime::validate_client_endpoint(probe); why.has_value()) {
            error = *why;
            return false;
        }
    // 客户端名同理：服务端 Connect 会硬拒空名与超长名，协议约束只有 core 有权威口径。
        probe.client_name = out.client_name;
        if (auto why = aqua::runtime::validate_client_identity(probe); why.has_value()) {
            error = *why;
            return false;
        }

    // 设备钉住：按 ID 校验存在性；空 ID = 跟随系统默认。设备枚举顺序不稳定，
    // 不能用下拉下标当身份。
        out.pin_device = s.pin_device && !s.device_id.empty();
        if (out.pin_device) {
            const bool known = std::any_of(devices.ids.begin(), devices.ids.end(),
                [&s](const aqua::audio::AudioDeviceId& id) { return id.value() == s.device_id; });
            if (!known) {
                error = "所选播放设备已不可用；请重新选择（或取消「固定使用此设备」）";
                return false;
            }
        }
        out.device_id = out.pin_device ? aqua::audio::AudioDeviceId(s.device_id)
                                       : aqua::audio::AudioDeviceId { };

        out.auto_reconnect = s.auto_reconnect;
        out.reconnect_delay_s = std::clamp(s.reconnect_delay_s, 1, 10);
    // 播放窗口参数：自定义预设参数（显式毫秒值）或预设档位解析，两者殊途同归
    // —— playout_effective 只做范围收敛；会话层拿到的永远是完整的 9 个毫秒值。
    // GUI 只写毫秒字段，不再写槽/包周期覆盖。
        out.playout = s.custom_config ? playout_effective(s.playout_custom) : playout_resolve(s.preset_index);
        out.request_codec_index = std::clamp(s.request_codec_index, 0, 2);
        out.request_packet_ms = s.request_packet_ms;
        out.request_opus_kbps = static_cast<std::uint32_t>(std::max(0, s.request_opus_kbps));
        out.playout_rate_control = s.playout_rate_control;
        out.playout_concealment = s.playout_concealment;
        out.playout_splice = s.playout_splice;
        out.playback_buffer_frames = s.playback_buffer_frames;
        out.endpoint_padding_periods = s.endpoint_padding_periods;

    // 播放参数在本地先验一遍：与 core 的 validate_client_playout_config 同一条规则，
    // 把最常见的坑当场显示成中文错误，不必等握手失败才看到英文 core 日志。
        probe.playout_capacity_ms = out.playout.capacity_ms;
        probe.playout_startup_target_ms = out.playout.startup_target_ms;
        probe.playout_stall_peak_cap_ms = out.playout.stall_peak_cap_ms;
        probe.estimator_stall_peak_decay_ms_per_sec = out.playout.stall_peak_decay_ms_per_sec;
        probe.estimator_stall_threshold_ms = out.playout.stall_threshold_ms;
        probe.playout_fixed_target_ms = out.playout.fixed_target_ms;
        probe.playout_floor_target_ms = out.playout.floor_target_ms;
        probe.event_eval_stall_peak_ms = out.playout.event_eval_threshold_ms;
        probe.playout_event_eval_min_interval_ms = out.playout.event_eval_interval_ms;
        probe.request_packet_ms = out.request_packet_ms;
        probe.request_opus_bitrate_kbps = out.request_opus_kbps;
        probe.playback.endpoint_padding_periods = out.endpoint_padding_periods;
        if (!(probe.playout_capacity_ms > 0.0)) {
            error = "缓冲容量必须大于 0 ms";
            return false;
        }
        if (out.request_packet_ms != 0.0) {
            const bool allowed = out.request_packet_ms == 2.5 || out.request_packet_ms == 5.0
                || out.request_packet_ms == 10.0 || out.request_packet_ms == 20.0
                || (out.request_packet_ms == 2.0 && out.request_codec_index == 1);
            if (!allowed) {
                error = out.request_packet_ms == 2.0
                    ? "2 ms 只允许显式请求 PCM 编码"
                    : "请求打包时长可选 2.5 / 5 / 10 / 20 ms（PCM 额外支持 2 ms）";
                return false;
            }
        }
        if (out.playout.fixed_target_ms > 0.0 && out.playout.floor_target_ms > 0.0) {
            error = "固定目标与手工硬下限互斥：二者只能开一个";
            return false;
        }
        if (out.playout.fixed_target_ms > 0.0) {
            if (auto why = aqua::runtime::validate_playout_fixed_target(probe); why.has_value()) {
                error = "固定目标非法：" + *why;
                return false;
            }
        }
        if (out.playout.floor_target_ms > 0.0) {
            if (auto why = aqua::runtime::validate_playout_floor_target(probe); why.has_value()) {
                error = "手工硬下限非法：" + *why;
                return false;
            }
        }
        if (auto why = aqua::runtime::validate_client_playout_config(probe); why.has_value()) {
            error = "播放参数非法：" + *why;
            return false;
        }
        return true;
    }

} // namespace

// ---- 设备轮询（主循环每帧调；内部 5 s 节流）----
// 从"连接卡片绘制时顺手刷新"提到主循环：卡片只在连接页可见，切到运行日志页后
// 就再也不会枚举——而热插拔处理恰恰要在任何页面上都生效。
// 顺便把"输出设备集合变了"推给 core：Windows 上以前没人推（只有 Android 的
// AudioManager 回调经 JNI 推），拔掉正在用的设备时 core 只能等错误发生，
// 「跟随系统默认」也没法主动换端点。
void poll_audio_devices(UiState& s)
{
    DeviceCache& cache = conn_panel_state().devices;
    if (!refresh_devices(cache)) {
        return; // 本帧没到枚举时刻，或枚举失败：失败时不推 core、不清用户选择
    }

    // 当前集合（跳过 index 0 的"系统默认（跟随）"占位，那不是物理设备）。
    std::vector<std::string> ids;
    ids.reserve(cache.ids.size());
    for (std::size_t i = 1; i < cache.ids.size(); ++i) {
        if (!cache.ids[i].empty()) {
            ids.push_back(cache.ids[i].value());
        }
    }

    // 枚举顺序不稳定：用 ID 重新解析下拉下标。选中的设备消失时回到系统默认，
    // 避免"同一个下标悄悄指向另一台设备"。
    if (!s.device_id.empty()) {
        std::size_t found = 0;
        for (std::size_t i = 1; i < cache.ids.size(); ++i) {
            if (cache.ids[i].value() == s.device_id) {
                found = i;
                break;
            }
        }
        if (found != 0) {
            s.device_index = static_cast<int>(found);
        } else {
            s.device_index = 0;
            s.device_id.clear();
            s.pin_device = false;
            log_buffer().append(kLogWarn,
                "selected playback device disappeared; following the system default");
        }
    }

    // 排序后再比较：WASAPI 的枚举顺序不保证稳定，单纯换顺序不该算"设备变化"
    // （否则每 5 s 就白推一次）。core 侧也是按集合处理的，顺序无意义。
    std::sort(ids.begin(), ids.end());
    if (!cache.has_notified) {
        cache.notified_ids = std::move(ids);
        cache.has_notified = true;
        return; // 首次枚举只记基线
    }
    if (ids == cache.notified_ids) {
        return; // 集合没变（换顺序不算变：我们比较的是同一份列表）
    }
    cache.notified_ids = ids;
    if (s.demo || s.phase != UiPhase::Connected) {
        return; // 没连上：core 里没有会话，下次连接会重新枚举
    }
    std::vector<aqua::audio::AudioDeviceId> present;
    present.reserve(ids.size());
    for (const std::string& id : ids) {
        present.emplace_back(id);
    }
    client_session().notify_devices_changed(std::move(present));
    log_buffer().append(kLogInfo,
        "audio device set changed: " + std::to_string(ids.size()) + " output(s)");
}

// ---- 连接 / 断开 ----
// 连接大按钮与菜单 文件→连接/断开共用本函数，避免两处状态机漂移。
// 两条路：
//   演示模式（AQUA_GUI_DEMO）  —— 不碰 core，只切一个假 phase，用于无服务端预览界面；
//   真实模式                   —— 交给 ClientSession（worker 线程跑 ClientRuntime）。
// 阶段本身由会话层快照驱动（main 循环每帧 apply_session_snapshot），本函数只在
// 演示路径下手动改 phase —— 单一事实来源，不两头写。
void toggle_connection(UiState& s)
{
    s.action_error.clear(); // 每次操作都清掉上一次的校验错误

    if (s.demo) {
        const bool connected = (s.phase == UiPhase::Connected);
        s.phase = connected ? UiPhase::Idle : UiPhase::Connected;
        s.connected_at = ImGui::GetTime();
        log_buffer().append(kLogInfo, connected ? "demo: disconnected (synthetic data)" : "demo: connected (synthetic data)");
        return;
    }

    // 连接中 / 重连中 / 已连接 都能"停"：
    //   / 已连接 → 正常断开；
    //   / 重连等待中 → 打断退避睡眠，直接回 Idle；
    //   / 首次握手还在跑 → 只置取消标志（runtime->stop() 会等 lifecycle_mutex_，
    //     那会把 UI 冻住；worker 在 start() 返回后自己收尾）。
    // 这条分支曾经是 `if (Connecting) return;` —— 配合"连接中按钮禁用"，
    // 重连期间的界面就是彻底锁死的（改不了地址、关不掉重连）。
    if (s.phase == UiPhase::Connecting || s.phase == UiPhase::Reconnecting
        || s.phase == UiPhase::Connected) {
        client_session().disconnect();
        return;
    }
    if (s.phase == UiPhase::Disconnecting) {
        return; // 正在收尾：按钮同时是禁用的，这里双保险
    }

    // Idle / Failed → 组装配置并发起连接
    SessionConfig config;
    std::string error;
    if (!build_session_config(s, conn_panel_state().devices, config, error)) {
        s.action_error = "无法连接：" + error;
        log_buffer().append(kLogError, s.action_error);
        return;
    }
    const auto start_result = client_session().connect(config);
    if (start_result != SessionStartResult::Started) {
        if (start_result == SessionStartResult::ThreadStartFailed) {
            s.action_error = "无法连接：" + client_session().poll().status_detail;
        } else {
            s.action_error = "无法连接：已有会话正在进行，请先取消或等待结束";
        }
        log_buffer().append(kLogWarn, s.action_error);
    }
}

// ---- 连接卡片 ----
// 顺序即视觉顺序；每个区块的间距由 ImGui 行距 + Dummy 微调，改动时跑一遍
// gui_check 探针核对矩形（本文件历史上有两次"控件重叠"都出自行距假设错误）。
void draw_connection_card(UiState& s)
{
    ConnectionPanelState& view = conn_panel_state();
    // 设备枚举已提到主循环（poll_audio_devices，5 s 节流）：那里还负责把集合变化
    // 推给 core，切到别的页面也不会漏掉热插拔。
    DeviceCache& devices = view.devices;

    // 设备列表可能因插拔变短，夹住下标。
    if (s.device_index < 0 || s.device_index >= static_cast<int>(devices.names.size())) {
        s.device_index = 0;
    }

    // 边框卡片高度自适应内容（不满高时下面是干净的窗口底色，原生观感）。
    // BeginChild 返回 false = 本帧整个卡片被裁掉，跳过内容即可；但 **EndChild
    // 必须照调**：BeginChildEx 内部无条件 Begin()（imgui.cpp:6620）已经把子窗口
    // 压栈，提前 return 而不配对会让 ImGui 每帧报 "Must call EndChild() and not
    // End()"，随后整棵窗口树错乱（2026-10-18 探针实测：1040×460 矮窗口下爆发）。
    if (!ImGui::BeginChild("##connect_card", ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
        ImGui::EndChild();
        return;
    }

    // ---- 连接期间锁定连接参数 ----
    // 地址 / 设备 / 网络预设都只在建连那一刻生效（播放窗口与路由都是连接属性），
    // 连接中改了不会生效。与其让控件"看起来能改"，不如明确锁住并给一行提示。
    // 演示模式不锁：那里没有真实会话，能自由操作控件正是预览界面的目的。
    // 连接中 / 已连接时锁住连接参数（地址 / 设备 / 网络预设都只在建连那一刻生效）。
    // 只置灰、不再加提示行：那行文字会把整张卡往下推一截，连接前后卡片高度不
    // 一致（用户 2026-10-18 反馈）。灰色 + tooltip 已足够表达"现在不能改"。
    const bool locked = !s.demo
        && (s.phase == UiPhase::Connecting || s.phase == UiPhase::Reconnecting
            || s.phase == UiPhase::Connected);
    ImGui::BeginDisabled(locked);

    // ---- 服务端地址 + 控制端口 + UDP 端口（标签一行、输入框一行）----
    // 两行三列：第一行三个标签、第二行三个输入框；列宽 3:1:1.3 等距拉伸，
    // IP 列最宽、端口列收窄。
    // 为什么拆两行而不是"每格 标签+输入框"的单行：imgui 表格会把单元格里
    // 第一个 framed 控件（InputText，ItemSize 的 text_baseline = FramePadding.y）
    // 经 TableEndCell 传播成 RowTextBaseline（imgui_tables.cpp），后续单元格
    // 的 Text 标签（ItemSize 基线传 0，imgui_widgets.cpp TextEx）行高被垫高
    // 一个 FramePadding.y，输入框随之低 5px——三列输入框因此不在一条水平线
    // 上（2026-10-16 截图实测：第一列比其余列高 4~5px，用户报"水平不对齐"）。
    // 拆行后每格都是行首 item，基线传播只影响行高、不影响 item 的绘制位置，
    // 三列自然对齐（指标条表格本就是这结构，所以从不错位）。
    if (ImGui::BeginTable("##addr", 3, ImGuiTableFlags_SizingStretchProp)) {
        // 列宽比例 2.4 : 1 : 1.4（原 3 : 1 : 1.3）。双栏后卡片内宽从 564 降到 392，
        // 按 3:1:1.3 分只剩 224/75/97——UDP 列的占位提示 "留空 = 跟随服务端"
        // 被裁成 "留空 = 跟随 Se…"（2026-10-18 截图实测）。IP 列 224 对
        // "192.168.1.10"（≈96px）本就富余，匀 20px 给 UDP 列即恢复完整提示。
        ImGui::TableSetupColumn("ip", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("控制", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("udp", ImGuiTableColumnFlags_WidthStretch, 1.4f);

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text("服务端地址");
        ImGui::TableNextColumn();
        ImGui::Text("控制端口");
        ImGui::TableNextColumn();
        ImGui::Text("UDP 端口");

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputTextWithHint("##server_ip", "192.168.1.10", s.server_ip, sizeof(s.server_ip))) {
            s.action_error.clear();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("服务端所在机器的地址（局域网内填它的内网 IP）。\n"
                              "同时用于控制面连接和数据面的目标地址。");
        }
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputTextWithHint("##server_port", "50051", s.server_port, sizeof(s.server_port),
                ImGuiInputTextFlags_CharsDecimal)) {
            s.action_error.clear();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("控制面（TCP）端口，要和服务端启动时一致，默认 50051。\n"
                              "连不上时先看这里，再看运行日志里的具体错误。");
        }
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        // 占位提示从 "留空 = 跟随服务端" 缩成 "跟随服务端"：双栏后 UDP 列只有
        // ~103px 可用，原提示 ≈145px 被裁成 "留空 = 跟随 Se…"（截图实测）。
        // 完整规则挪进 tooltip，语义不丢。
        if (ImGui::InputTextWithHint("##udp_port", "跟随服务端", s.udp_port, sizeof(s.udp_port),
                ImGuiInputTextFlags_CharsDecimal)) {
            s.action_error.clear();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("留空表示采用服务端通告的 UDP 端口（CLI 的 --udp-port-override）。\n填写表示覆盖服务端通告的数据面端口（NAT / 端口映射时用）。");
        }

        ImGui::EndTable();
    }

    // ---- 客户端名称（CLI 的 --client-name）----
    // 服务端日志里用来识别"是哪台机器在播"；协议约束（非空、≤128 字节）由 core 的
    // validate_client_identity 在发起连接时校验，这里只负责输入。输入框缓冲区长
    // 129 = 上限 + 1，天然截到 128 字节。
    // 标签与输入框**同行**：竖着排会多占一整行，把下半屏遥测面板压到装不下链路卡
    // （760 高的窗口下实测过：链路卡只剩标题）。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("客户端名称");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##client_name", "aqua-client", s.client_name,
            sizeof(s.client_name))) {
        s.client_name_explicit = true;
        s.action_error.clear();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("服务端日志里显示本机的名字（CLI 的 --client-name）。\n"
                          "默认取系统主机名，可改成任何便于分辨的名字；\n"
                          "不能为空、最长 128 字节，改动于下次连接生效。");
    }

    // ---- 播放设备（index 0 表示 系统默认）----
    // 连接中 / 断开中：设备只在建连那一刻定，锁住。
    // **已连接：故意不锁**——播放中点下拉就是立即切换输出设备（core 的
    // set_playback_device 走完整候选链 + 回滚，与 Android 的播放设备弹层同一语义）。
    // 之前桌面版这里一刀锁死：想换个音箱输出必须先断开再重连，白断一次音。
    const bool switching = (s.phase == UiPhase::Connected && !s.demo);
    if (switching) {
        ImGui::EndDisabled(); // 只放开设备这一段，后面的勾选框 / 预设仍锁着
    }
    ImGui::Text("播放设备");
    ImGui::SetNextItemWidth(-FLT_MIN);
    const char* preview = devices.names[static_cast<std::size_t>(s.device_index)].c_str();
    if (ImGui::BeginCombo("##device", preview)) {
        for (int i = 0; i < static_cast<int>(devices.names.size()); ++i) {
            const bool selected = (i == s.device_index);
            if (ImGui::Selectable(devices.names[static_cast<std::size_t>(i)].c_str(), selected)) {
                s.device_index = i;
                s.device_id = (i > 0 && i < static_cast<int>(devices.ids.size()))
                    ? devices.ids[static_cast<std::size_t>(i)].value()
                    : std::string();
                // 切回「系统默认（跟随）」时把"钉住"一并取消：留着勾选状态会让
                // 下面那个勾选框显示为"已钉住但禁用"，自相矛盾。
                if (i == 0) {
                    s.pin_device = false;
                } else {
                    // 选具体设备 = 钉住它。**与是否已连接无关**：以前 pin_device 只在
                    // 播放中（switching）置位，于是"先在下拉里选好设备、再点连接"
                    // 组装出的配置里 pin_device 仍是 false → 从系统默认起步
                    // （用户 2026-10-19 反馈；播放中手动切换一直是正常的）。
                    s.pin_device = true;
                }
                // 播放中选择设备 = 立即切换，而不是只改下次连接的起步目标。
                // 候选链与回滚都在 core 里；请求进入独立控制线程，实际结果由
                // 诊断快照与运行日志呈现，UI 不等待设备事务。
                if (switching) {
                    s.action_error.clear();
                    if (i == 0) {
                        if (client_session().set_playback_device(std::nullopt)) {
                            log_buffer().append(kLogInfo,
                                "playback device: switch requested (follow system default)");
                        } else {
                            s.action_error = "设备切换请求被拒绝：当前无法切回系统默认";
                            log_buffer().append(kLogWarn, s.action_error);
                        }
                    } else {
                        const std::string name = devices.names[static_cast<std::size_t>(i)];
                        if (client_session().set_playback_device(
                                devices.ids[static_cast<std::size_t>(i)])) {
                            log_buffer().append(kLogInfo,
                                "playback device: switch requested: " + name);
                        } else {
                            s.action_error = "设备切换请求被拒绝：" + name;
                            log_buffer().append(kLogWarn, s.action_error);
                        }
                    }
                }
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        if (switching) {
            ImGui::SetTooltip("播放中：选择即立即切换输出设备（断开重连不需要）。");
        } else if (!devices.platform_supported) {
            ImGui::SetTooltip("当前平台没有音频后端（Linux / macOS 播放待实现）。\nWindows 上这里会列出全部输出设备。");
        } else {
            ImGui::SetTooltip("本次连接使用的输出设备；「系统默认」= 跟随系统默认输出。");
        }
    }
    if (!devices.enumeration_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, semantic_warn());
        ImGui::TextWrapped("设备枚举失败：%s（%s）", devices.enumeration_error.c_str(),
            devices.names.size() > 1 ? "保留上次成功列表" : "暂用系统默认");
        ImGui::PopStyleColor();
    }

    if (switching) {
        ImGui::BeginDisabled(locked); // 恢复设备段之前的锁定状态
    }

    // ---- 勾选框：设备钉住 ----
    // 用户 2026-10-16：固定使用此设备与断线自动重连不再并排；断线自动重连移至
    // 设置窗口（draw_settings_window 的「连接」段）；固定使用此设备改为与上面的
    // 「当前输出」同一行、右对齐（用户 2026-10-19：两行太占高度）。勾选框总宽 =
    // GetFrameHeight()（方框边长）+ ItemInnerSpacing.x + 文本宽
    // （imgui_widgets.cpp Checkbox 的 total_bb 公式），据此右对齐。
    // 必须用 set_cursor_right_x 而非 same_line_right：上面是全宽下拉框，用
    // SameLine 会把勾选框拽回下拉框那一行（重叠）。
    const ImGuiStyle& st = ImGui::GetStyle();
    const float pin_cb_w = ImGui::GetFrameHeight() + st.ItemInnerSpacing.x
        + ImGui::CalcTextSize("固定使用此设备").x;
    // 选了"系统默认"时钉住无意义（本来就是跟随），禁用而不是让它看起来可点。
    const bool pin_meaningful = !s.device_id.empty();
    const auto draw_pin_checkbox = [&]() {
        if (!pin_meaningful) {
            ImGui::BeginDisabled();
        }
        const bool changed = ImGui::Checkbox("固定使用此设备", &s.pin_device);
        if (!pin_meaningful) {
            ImGui::EndDisabled();
        }
        if (changed && switching) {
            s.action_error.clear();
            // 播放中勾/取消勾也要立即生效：取消 = 交回系统默认，勾上 = 钉住当前
            // 下拉选中的设备。与下拉选择走同一条 core 事务。
            const bool ok = s.pin_device && !s.device_id.empty()
                ? client_session().set_playback_device(
                      aqua::audio::AudioDeviceId(s.device_id))
                : client_session().set_playback_device(std::nullopt);
            log_buffer().append(ok ? kLogInfo : kLogWarn,
                ok ? "playback device: pin state change requested"
                   : "playback device: pin state change request rejected");
            if (!ok) {
                s.pin_device = !s.pin_device;
                s.action_error = "设备切换请求被拒绝：无法应用固定设备状态";
            } else if (!s.pin_device) {
                s.device_index = 0;
                s.device_id.clear();
            }
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!pin_meaningful) {
                ImGui::SetTooltip("先在上面选一个具体设备，才能钉住它。");
            } else {
                ImGui::SetTooltip("勾选表示钉住下拉所选设备（设备消失时按回退链处理）；\n不勾表示跟随系统默认输出设备。");
            }
        }
    };
    if (switching) {
        // 已连接：左「当前输出」+ 右「固定使用此设备」同一行。
        // 文本按"右端要放勾选框"的可用宽度裁切，悬停看全名。
        const auto& diag = s.session.diag;
        std::string id = diag.stream.device_id.value();
        if (id.empty()) {
            id = diag.requested_device_id.value();
        }
        std::string name = "跟随系统默认";
        if (!id.empty()) {
            name = id; // 设备已不在列表（拔出）时显示 id 原文：比"音频设备"更有信息量
            for (std::size_t i = 0; i < devices.ids.size(); ++i) {
                if (devices.ids[i].value() == id) {
                    name = devices.names[i];
                    break;
                }
            }
        }
        const std::string text = "当前输出：" + name;
        const float avail = std::max(60.0f,
            ImGui::GetContentRegionAvail().x - pin_cb_w - 12.0f);
        const bool clipped = (ImGui::CalcTextSize(text.c_str()).x > avail);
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
        ImGui::SameLine(0.0f, 0.0f); // 与上面的文本同一行
        set_cursor_right_x(pin_cb_w);
        draw_pin_checkbox();
    } else {
        set_cursor_right_x(pin_cb_w);
        draw_pin_checkbox();
    }

    // ---- 网络预设滑条（10 档，与 Android 同名同值）：标签独立一行，滑条下一行 ----
    // 用户设计变更（2026-10-16）：标签不再与滑条挤在同一行。ImGui 1.92 的
    // 滑条把标签画在滑条框的右侧，若给滑条设填充宽度（-FLT_MIN）标签会被
    // 挤出内容区右缘遭裁切，因此标签用独立 Text、滑条用空标签填充剩余宽度；
    // 档位名由 format 参数画在框内。
    // 悬浮提示（用户 2026-10-17："希望变得更详细"）：由 playout_presets 生成完整
    // 参数表（9 项），与设置→高级 tab 同一数据源。
    // 勾了「自定义预设参数」时整条置灰：档位不再生效，继续能拖只会误导。
    ImGui::Text("网络预设");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (!s.custom_config) {
        if (ImGui::SliderInt("##preset", &s.preset_index, 0, kPlayoutPresetCount - 1, playout_preset_label(s.preset_index))) {
            s.action_error.clear();
            // 拖动即换档；改动于下次连接生效（播放窗口参数是连接属性）。
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", playout_preset_tooltip(s.preset_index).c_str());
        }
    } else {
        ImGui::BeginDisabled();
        int preset_ro = s.preset_index; // 置灰但仍显示当前档位名
        ImGui::SliderInt("##preset", &preset_ro, 0, kPlayoutPresetCount - 1, playout_preset_label(s.preset_index));
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("已勾选「自定义预设参数」：抖动缓冲改用高级参数里的值，\n上面的网络预设档位不再生效。");
        }
    }

    // ---- 自定义预设参数勾选框 + 高级参数按钮（用户 2026-10-16）----
    // 滑块下方靠右一排：[✓]自定义预设参数  [高级参数…]。按钮直接把设置框拉到
    // 「高级」tab（用户 2026-10-17：不再单开一个占位窗，统一进设置框）。
    // 同理用 set_cursor_right_x：上面是全宽滑条，SameLine 会把本排拽回滑条行。
    const float cc_cb_w = ImGui::GetFrameHeight() + st.ItemInnerSpacing.x
        + ImGui::CalcTextSize("自定义预设参数").x;
    const float adv_btn_w = ImGui::CalcTextSize("高级参数…").x + st.FramePadding.x * 2.0f;
    set_cursor_right_x(cc_cb_w + adv_btn_w + st.ItemInnerSpacing.x);
    // 走 set_custom_config（不直接绑字段）：开启那一刻把当前档位的值抄进
    // playout_custom，高级 tab 的滑条从用户刚看过的档位起步，而不是 core 默认。
    bool custom = s.custom_config;
    if (ImGui::Checkbox("自定义预设参数", &custom)) {
        set_custom_config(s, custom);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("勾选表示在「高级」里逐项微调抖动缓冲参数，\n上面的网络预设档位随后置灰（不再生效）。\n改动于下次连接生效。");
    }
    ImGui::SameLine(0.0f, st.ItemInnerSpacing.x);
    if (ImGui::Button("高级参数…")) {
        s.settings_tab = kSettingsAdvanced; // 请求位：设置框这次直接落高级 tab
        s.show_settings = true;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (locked) {
            ImGui::SetTooltip("可以查看当前参数；连接中不能修改，断开后才能编辑。");
        } else {
            ImGui::SetTooltip("打开 设置 → 高级，调整流请求、播放缓冲和容错选项。");
        }
    }

    // 流请求摘要：组合框在「设置 → 高级」，这里只显示当前意图，用户不用打开
    // 设置就知道下一次连接会请求什么。
    {
        const char* requested_codec = s.request_codec_index == 1 ? "PCM"
                                                                 : (s.request_codec_index == 2 ? "Opus" : "跟随服务端");
        const std::string packet = s.request_packet_ms > 0.0
            ? format_ms(s.request_packet_ms)
            : std::string("跟随服务端");
        const std::string kbps = s.request_opus_kbps > 0
            ? std::to_string(s.request_opus_kbps) + " kbps"
            : std::string("默认");
        ImGui::TextDisabled("流请求：%s / 打包 %s / Opus %s",
            requested_codec, packet.c_str(), kbps.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("这是握手偏好，不是硬要求：服务端可拒绝或改用别的时长；\n"
                              "实际值以「音频格式」行和 设置→统计 为准。");
        }
    }

    // 连接参数区到此为止：解除整段禁用（下面的按钮自己管可用性）。
    ImGui::EndDisabled();

    // ---- 连接 / 断开按钮（草图要求的"大号"：全宽 + 加高 + 大字）----
    // 用户 2026-10-16 反馈"连接看起来有点小"：按当前字号放大 1.25 倍
    // （随设置里的字号 / DPI 联动，PushFont 的 size 参数是逻辑像素），
    // 高度同步 46 → 50 容纳大字。ImGui 1.92 对非常规字号惰性烘焙，即时生效。
    // 可用性：连接中 / 断开中禁用（避免重复点击把状态机搅乱）；其余状态可点
    // ——演示模式切假 phase，真实模式走 ClientSession。
    // 可用性：只有"正在断开"期间禁用（避免重复点击把状态机搅乱）。
    // 连接中 / 重连中**可点**——点了就是取消（见 toggle_connection）。
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    const bool connected = (s.phase == UiPhase::Connected);
    const bool busy = (s.phase == UiPhase::Disconnecting);
    const char* button_label = "连  接";
    if (connected) {
        button_label = "断  开";
    } else if (s.phase == UiPhase::Connecting) {
        button_label = "取消连接";
    } else if (s.phase == UiPhase::Reconnecting) {
        button_label = "取消重连";
    }
    if (busy) {
        ImGui::BeginDisabled();
    }
    ImGui::PushFont(ImGui::GetFont(), ImGui::GetFontSize() * 1.25f);
    if (ImGui::Button(button_label, ImVec2(-FLT_MIN, 50.0f))) {
        toggle_connection(s);
    }
    ImGui::PopFont();
    if (busy) {
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("正在断开…");
        }
    }

    // 错误统一放在连接按钮下方：本地校验失败与 worker 的终态原因都能直接看到，
    // 不再要求用户去运行日志页翻英文错误。
    std::string connection_error;
    if (!s.action_error.empty()) {
        connection_error = s.action_error;
    } else if (s.phase == UiPhase::Failed) {
        connection_error = s.session.status_detail;
    }
    if (!connection_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
        ImGui::TextWrapped("%s", connection_error.c_str());
        ImGui::PopStyleColor();
    }

    // 卡片到此结束（用户 2026-10-18：下面的分隔线与指标条整段删除——指标表
    // 已挪进下方的遥测面板，卡片只负责"填地址 → 点连接"，高度因此缩到 ~320px，
    // 给可视化留出更多纵向空间）。

    ImGui::EndChild();
}

} // namespace aqua::gui
