package com.aquawius.aqua

import android.util.Log
import com.aquawius.aqua.native.AquaJbDiag
import com.aquawius.aqua.native.AquaJcDiag
import com.aquawius.aqua.native.AquaLedger
import com.aquawius.aqua.native.AquaNative
import com.aquawius.aqua.native.AquaNetDiag
import com.aquawius.aqua.native.AquaPlaybackDiag
import com.aquawius.aqua.native.AquaStateDiag
import com.aquawius.aqua.native.AquaStoreDiag
import com.aquawius.aqua.native.AquaStreamDiag

/** JNI v2 毫秒负载的布局版本：与 `AQUA_CAPI_ABI_VERSION` 一致（当前 2）。
 *  native 侧逐值校验，不匹配返回 0（**不回退**到旧槽参数）。 */
private const val MS_PAYLOAD_VERSION = 2.0

/** `AQUA_MS_ALL`：七个毫秒字段全部置位（App 总是显式发送解析后的有效值）。 */
private const val MS_PRESENT_ALL = 0x7F

/**
 * 客户端运行状态，对应 C 侧 RuntimeState（aqua_runtime_state 枚举镜像）。
 * 数值与 core 枚举声明顺序一一对应，禁止改动。
 */
enum class AquaRuntimeState(val code: Int, val label: String) {
    CREATED(0, "未连接"),
    STARTING(1, "连接中"),
    RUNNING(2, "播放中"),
    DEGRADED(3, "已降级"),
    STOPPING(4, "停止中"),
    STOPPED(5, "已停止");

    companion object {
        fun fromCode(code: Int): AquaRuntimeState =
            entries.firstOrNull { it.code == code } ?: CREATED
    }
}

/** 本地播放状态，对应 C 侧 PlaybackState（aqua_playback_state 枚举镜像）。
 *  数值与 core 枚举声明顺序一一对应，禁止改动。 */
enum class AquaPlaybackState(val code: Int, val label: String) {
    INACTIVE(0, "未激活"),
    STARTING(1, "启动中"),
    RUNNING(2, "运行中"),
    SWITCHING(3, "切换中"),
    FATAL(4, "致命错误");

    companion object {
        fun fromCode(code: Int): AquaPlaybackState =
            entries.firstOrNull { it.code == code } ?: INACTIVE
    }
}

/** 播放路由的意图归属，对应 C 侧 aqua::audio::RouteIntentOwner
 *  （aqua_route_mode 枚举镜像；code 由 core 的 static assert 锁定，不得改动）。
 *  路由是连接属性，不持久化；每次连接以"跟随系统"起步（除非起步指定设备）。
 *  注意 PREFERRED_DEVICE 在播放侧是"优先 + 不可用时降级到系统输出"，不是"固定"——
 *  移动端永不主动静音优先；采集侧的同名归属才是严格钉住（丢失即停）。 */
enum class AquaRouteMode(val code: Int, val label: String) {
    FOLLOW_SYSTEM(0, "跟随系统"),
    PREFER_CURRENT(1, "优先当前设备"),
    PREFERRED_DEVICE(2, "指定设备");

    companion object {
        fun fromCode(code: Int): AquaRouteMode =
            entries.firstOrNull { it.code == code } ?: FOLLOW_SYSTEM
    }
}

/** 切换事务结果，对应 C 侧 SwitchOutcome（aqua_switch_outcome 枚举镜像）。 */
enum class AquaSwitchOutcome(val code: Int, val label: String) {
    NONE(0, "未切换"),
    SWITCHED(1, "已切换"),
    ROLLED_BACK(2, "已恢复原设备"),
    FELL_BACK_TO_SYSTEM(3, "已回退系统输出"),
    FATAL(4, "切换失败");

    companion object {
        fun fromCode(code: Int): AquaSwitchOutcome =
            entries.firstOrNull { it.code == code } ?: NONE
    }
}

/** 运行期音频错误，对应 C 侧 AudioError 枚举镜像。 */
enum class AquaAudioError(val code: Int, val label: String) {
    NONE(0, "无"),
    DEVICE_NOT_FOUND(1, "设备不存在"),
    DEVICE_UNAVAILABLE(2, "设备不可用"),
    DEVICE_DISCONNECTED(3, "设备已断开"),
    FORMAT_UNSUPPORTED(4, "格式不支持"),
    NOT_SUPPORTED(5, "不支持的操作"),
    PERMISSION_DENIED(6, "权限被拒"),
    ALREADY_RUNNING(7, "已在运行"),
    NOT_RUNNING(8, "未在运行"),
    INVALID_ARGUMENT(9, "参数无效"),
    BACKEND_FAILED(10, "后端失败");

    companion object {
        fun fromCode(code: Int): AquaAudioError =
            entries.firstOrNull { it.code == code } ?: NONE
    }
}

/** 音频编码，对应 core AudioEncoding（与 proto 枚举同数值）。 */
enum class AquaEncoding(val code: Int, val label: String, val bitsPerSample: Int) {
    INVALID(0, "未知", 0),
    PCM_S16LE(1, "PCM S16LE", 16),
    PCM_S32LE(2, "PCM S32LE", 32),
    PCM_F32LE(3, "PCM F32LE", 32),
    PCM_S24LE(4, "PCM S24LE", 24),
    PCM_U8(5, "PCM U8", 8);

    companion object {
        fun fromCode(code: Int): AquaEncoding =
            entries.firstOrNull { it.code == code } ?: INVALID
    }
}

/** host:port 格式化：IPv6 字面量加方括号，IPv4 不加；已带方括号则原样。 */
fun formatHostPort(host: String, port: Int): String =
    if (host.contains(':') && !host.startsWith('[')) "[$host]:$port" else "$host:$port"

/** 连接结果（音频契约 + 数据面 endpoint），对应 C 侧 aqua_connect_result_t。 */
data class AquaConnectResult(
    val sessionId: Long,
    val advertisedUdpAddress: String,
    val advertisedUdpPort: Int,
    val encoding: AquaEncoding,
    val channels: Int,
    val sampleRate: Int,
    val frameCount: Int,
    /** 动态值：当前学到的实际对端（HeartbeatAck 来源），每次有效 HeartbeatAck 刷新；
     *  不是一次性初始化参数；空串 = 尚未学到。 */
    val learnedUdpAddress: String,
    val learnedUdpPort: Int,
) {
    /** 一个「槽」的毫秒数 = 每包帧数 F ÷ 采样率。诊断里所有槽数刻度**唯一的**换算基准，
     *  它**随会话格式变**（采样率 / 声道 / F 都由服务端按格式选定），所以 UI 里任何
     *  槽→毫秒的换算都必须用它 —— 写死 3.65 只在默认格式（48kHz、175 帧）下才成立。
     *  播放调参自 P6c 起不再用槽（一律毫秒）；这里只服务诊断显示。
     *  0 = 尚未连接 / 未知。 */
    val packetMs: Double
        get() = if (sampleRate > 0 && frameCount > 0) frameCount * 1000.0 / sampleRate else 0.0

    /** 码率（kbps）：采样率 × 声道 × 位深 / 1000。 */
    val bitRateKbps: Int
        get() = if (encoding.bitsPerSample > 0) {
            sampleRate * channels * encoding.bitsPerSample / 1000
        } else {
            0
        }
}

/**
 * core 的播放窗口默认值（毫秒口径）与旧槽→毫秒换算因子。
 *
 * **0 = 采用 core 默认值**（与 C API v2 的 field semantics 对齐：v2 的 present
 * 位图让"未设置"与"显式 0"可区分；App 在发 JNI 前把 0 解析成这里的默认值，
 * 因为 v2 的 capacity 不接受 0、startup 的 0 表示"只用几何地板"）。
 * 数值与 `aqua_core` 的 `PLAYOUT_DEFAULT_*` / `ESTIMATOR_*` 保持一致，改 core 时同步。
 */
object PlayoutDefaults {
    const val CAPACITY_MS = 110
    const val STARTUP_TARGET_MS = 11
    const val STALL_PEAK_CAP_MS = 44
    const val STALL_PEAK_DECAY_MS_PER_SEC = 20.0
    /** stall 门的 auto 哨兵：-1 = max(5 × 包时长, 15 ms)；0 = 关检测。 */
    const val STALL_THRESHOLD_AUTO_MS = -1
    const val FIXED_TARGET_MS = 0

    /** 旧槽 → 毫秒的唯一换算因子：1000 × 175 / 48000 = 3.645833... ms/槽
     *  （默认 PCM F=175 @48 kHz）。只用于读取旧 `jb_*` 偏好，绝不把旧槽数当毫秒。 */
    const val LEGACY_SLOT_MS = 1000.0 * 175.0 / 48000.0

    /** 0 = core 默认 110 ms。 */
    fun effectiveCapacityMs(raw: Int): Int = if (raw > 0) raw else CAPACITY_MS

    /** 0 = core 默认 11 ms（v2 上显式 0 是"只用几何地板"，由 core 校验接受）。 */
    fun effectiveStartupTargetMs(raw: Int): Int = if (raw > 0) raw else STARTUP_TARGET_MS

    /** 0 = core 默认 44 ms（**不是关闭**；关闭峰值项只在 CLI 暴露）。 */
    fun effectiveStallPeakCapMs(raw: Int): Int = if (raw > 0) raw else STALL_PEAK_CAP_MS

    /** 0 = core 默认 20 ms/s（不是永久保持）。 */
    fun effectiveStallPeakDecayMsPerSec(raw: Double): Double =
        if (raw > 0.0) raw else STALL_PEAK_DECAY_MS_PER_SEC

    /** <0 = auto（原样保留 -1 哨兵）；0 = 关检测；>0 = 精确毫秒门。 */
    fun effectiveStallThresholdMs(raw: Int): Int = if (raw < 0) STALL_THRESHOLD_AUTO_MS else raw

    /** 0 = 自适应；负值收敛到 0。 */
    fun effectiveFixedTargetMs(raw: Int): Int = if (raw > 0) raw else FIXED_TARGET_MS
}

/**
 * 播放窗口参数的延迟梯度预设（毫秒口径）：滑块从左到右 = 延迟从小到大 / 网络从优良到恶劣。
 *
 * 预设表由旧的槽口径按 [PlayoutDefaults.LEGACY_SLOT_MS] 换算（默认 PCM
 * F=175 @48 kHz），非 0 旧值四舍五入到毫秒；旧 0 保持 0 = 采用 core 默认
 * （容量 110 / 起步 11 / 断流上限 44 / 衰减 20 ms/s），**不是 0 ms**。
 * 旧断流门槛「5 个包周期」换成 core 的 auto（-1），不换算成 18.2 ms——包周期
 * 没有包时长就无法变成毫秒，auto 与旧默认在语义上等价、且随 ptime 自适应。
 * 旧的欠载惩罚已无实现，整项删除。
 *
 * **0 = 采用 core 默认值**（断流门槛的哨兵是 -1 = auto）：预设只写"需要偏离
 * 默认"的项，这样 core 默认值随版本演进时预设不会被冻结成一份过期值。
 *
 * `hint` 是滑块下方的短说明；`summary` 是完整理由。毫秒与 ptime 解耦：同一个
 * 26 ms 在 2 ms / 5 ms / 10 ms 包下都是 26 ms（诊断里的槽只用于显示）。
 *
 * **排序约束（五条轴一起单调，"越右越抗网络"）**：容量、起步目标、断流应对上限、
 * 固定目标从左到右单调**不减**，断流记忆衰减单调**不增**（记得越久）；断流门槛
 * 全部 auto。改档位后请重新校验单调。
 */
enum class PlayoutPreset(
    val label: String,
    val hint: String,
    val summary: String,
    val capacityMs: Int = 0,
    val startupTargetMs: Int = 0,
    val stallPeakCapMs: Int = 0,
    val stallPeakDecayMsPerSec: Double = 0.0,
    val stallThresholdMs: Int = PlayoutDefaults.STALL_THRESHOLD_AUTO_MS,
    val fixedTargetMs: Int = PlayoutDefaults.FIXED_TARGET_MS,
) {
    ULTRA_LOW(
        label = "极低延迟",
        hint = "容量 58 ms｜断流应对上限 15 ms",
        summary = "容量 58 ms；断流应对上限 15 ms。运行期 target 上限是 T_max = capacity − ceil(20 ms/ptime)，\n" +
                "按常见包长约 38–40 ms（不再是容量的 2/3；2/3 只约束起步 target）。\n" +
                "注意 core 按会话 ptime 把容量换算成槽并要求 4..512 槽：58 ms 在 20 ms 包下只有 3 槽，\n" +
                "会被拒绝连接；本档适合 2/5/10 ms 的短包会话。\n" +
                "起步目标不写死（0 = core 默认 11 ms），运行期下限跟随几何地板：这是当前回放几何下压不下去的线。\n" +
                "适用于局域网内的实时对讲与游戏语音。网络条件劣化时欠载概率上升，" +
                "此时应选择右侧相邻档位。",
        capacityMs = 58,
        stallPeakCapMs = 15,
        stallPeakDecayMsPerSec = 10.0,
    ),
    LAN(
        label = "LAN",
        hint = "起步 18 ms｜断流应对上限 29 ms",
        summary = "同网段有线 / 机房直连：stall ≈ 0，网络干净时水位自己压到几何地板。\n" +
                "起步目标 18 ms 只比 core 默认多一层保险（NIC 中断聚合、交换机缓存的偶发小间隙），\n" +
                "不断流记忆、不加余量 —— 有线链路不需要为 p99 垫水位。若此档仍欠载，先查网卡 / 交换机 /\n" +
                "发送端调度，而不是往右拖滑块。",
        startupTargetMs = 18,
        stallPeakCapMs = 29,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI(
        label = "Wi-Fi",
        hint = "默认：起步 26 ms｜断流应对上限 36 ms",
        summary = "手机默认档：日常 Wi-Fi 到达空隙 p50 ≈ 20 ms、p90 ≈ 24.5 ms，\n" +
                "起步目标 26 ms 盖住 p90；断流应对上限 36 ms 兜偶发的 40 ms 级空隙，\n" +
                "记忆衰减保持 10 ms/s（空口拥塞是瞬时的，一次事故不该换来几分钟的高水位）。\n" +
                "与右侧「稳定优先」的区别就是少 7 ms 起步、少 8 ms 余量 —— 网络好时水位能压更低，\n" +
                "代价是 p99 空隙会先触发 concealment。欠载归零请右移一档。",
        startupTargetMs = 26,
        stallPeakCapMs = 36,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI_SMOOTH(
        label = "Wi-Fi 稳定优先",
        hint = "推荐起点：起步 33 ms｜断流应对上限 44 ms",
        summary = "实测驱动的一档（软路由 / 家用 AP 的 Wi-Fi）：到达空隙中位数 20 ms、\n" +
                "99 分位 29 ms、偶发 40 ms 以上。把起步目标锁在 33 ms 直接覆盖 99 分位空隙，\n" +
                "断流应对上限抬到 44 ms，实测可把欠载压到接近零；容量跟随 core 默认 110 ms。\n" +
                "代价是网络好转时水位也不会低于 33 ms —— 要更低延迟请退回左侧档位。",
        startupTargetMs = 33,
        stallPeakCapMs = 44,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI_CROWDED(
        label = "Wi-Fi 拥挤",
        hint = "起步 44 ms｜断流应对上限 51 ms",
        summary = "同一条局域网，但空口在抢：起步目标抬到 44 ms 覆盖更差的分位，\n" +
                "断流应对上限 51 ms。为什么只比上一档多 11 ms、而不取公网档的 58：\n" +
                "Wi-Fi 的拥塞是瞬时的（空口重传、AP 排队），一次事故不该换来几分钟的高水位，\n" +
                "所以记忆衰减仍是 10 ms/s（一次 300 ms 断流约 30 s 后余量开始回落）。\n" +
                "要更大上限、更久记忆请用右侧「公网」。",
        startupTargetMs = 44,
        stallPeakCapMs = 51,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WAN(
        label = "公网",
        hint = "容量 219 ms｜起步 44 ms",
        summary = "跨地域 / VPN / 4G-5G：容量 219 ms → target 上限约 200 ms，容纳持续抖动，\n" +
                "起步目标同为 44 ms，断流应对上限 58 ms 覆盖常态化长间隙，\n" +
                "记忆衰减放慢到 5 ms/s（同样一次 300 ms 断流要约 60 s 才回落，比 Wi-Fi 档久一倍）。\n" +
                "与「Wi-Fi 拥挤」的差别正在这三处：上限翻倍、余量多 7 ms、记忆久一倍。",
        capacityMs = 219,
        startupTargetMs = 44,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
    ),
    MS_50(
        label = "50 ms",
        hint = "起步 51 ms｜容量 219 ms",
        summary = "起步目标 51 ms（约 50 ms；容量 219 ms → target 上限约 200 ms），\n" +
                "断流应对上限 58 ms。适用于抖动中等且不希望开播水位进一步下探的场景。\n" +
                "注意「起步目标」只影响开播，不是运行期硬下限——运行期下限仍由几何 / 漂移地板合成。",
        capacityMs = 219,
        startupTargetMs = 51,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
    ),
    MS_100(
        label = "100 ms",
        hint = "起步 98 ms｜容量 219 ms",
        summary = "在公网档之上把起步目标抬到 98 ms（容量 219 ms → target 上限约 200 ms），\n" +
                "断流应对上限 58 ms。开播即有较高水位，适合链路恢复慢、不愿反复欠载的场合。\n" +
                "「起步目标」只影响开播，不是运行期硬下限。",
        capacityMs = 219,
        startupTargetMs = 98,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
    ),
    WEAK(
        label = "弱网",
        hint = "容量 292 ms｜起步 117 ms",
        summary = "移动网络边缘 / 拥塞 AP：容量 292 ms（target 上限约 270 ms），起步目标 117 ms，\n" +
                "断流应对上限 58 ms。散点丢包只把到达间隔拉到约 2 个包周期，远低于断流判定\n" +
                "门槛（auto），断流应对项基本看不见它们；这一档用更大的容量与更高的起步水位\n" +
                "换连续播放，代价是延迟显著增加。",
        capacityMs = 292,
        startupTargetMs = 117,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
    ),
    MS_200(
        label = "200 ms",
        hint = "起步 201 ms｜容量 438 ms",
        summary = "容量 438 ms（target 上限约 418 ms），起步目标 201 ms，断流应对上限 73 ms。\n" +
                "持续劣化的链路用它换连续播放，代价为固定延迟显著增加；\n" +
                "档位越靠右，越不该指望现场手动追参数。",
        capacityMs = 438,
        startupTargetMs = 201,
        stallPeakCapMs = 73,
        stallPeakDecayMsPerSec = 5.0,
    ),
    HOSTILE(
        label = "恶劣",
        hint = "容量 583 ms｜起步 292 ms",
        summary = "最后一档：容量 583 ms（target 上限约 563 ms），起步目标 292 ms，断流应对上限 88 ms、\n" +
                "记忆衰减 3 ms/s。\n" +
                "适用于链路质量极差、以播放连续性优先于实时性的场景（如弱信号下的单向收听）。" +
                "若该档位仍无法满足，则已超出参数可调节范围。",
        capacityMs = 583,
        startupTargetMs = 292,
        stallPeakCapMs = 88,
        stallPeakDecayMsPerSec = 3.0,
    ),
}

/**
 * 回放客户端封装：薄包装 AquaNative，配置 + 生命周期 + 轮询查询。
 *
 * 轮询模型（无 native 回调）：调用方周期拉取 state()/diagnostics()/connectResult()。
 * 句柄不是线程安全的，create/start/stop/destroy 需串行调用（与 C API 契约一致）；
 * 查询可任意线程。
 *
 * 生命周期（一次性）：create → start（成功则 RUNNING/DEGRADED，失败则 STOPPED）
 * → stop → destroy。重连 = destroy 后重新 create（由 Controller 层驱动）。
 */
class AquaClient(
    val rpcIp: String,
    val rpcPort: Int,
    val clientName: String,
    val capacityMs: Int = 0,       // 0 = core 默认 110 ms（不是 0 ms）
    val heartbeatHandshakeIntervalMs: Int = 0,         // 0 = core 默认 1000ms
    val playbackFramesPerBuffer: Int = 0, // 0 = backend 自适应（设计决议）
    val udpForcePort: Int = 0,            // 0 = 采用 server 通告
    val logLevel: Int = -1,               // -1 = 保持进程当前级别
    val playbackLowLatency: Boolean = true, // Android AAudio: true = LOW_LATENCY + SHARED, false = NONE + SHARED
    val playbackPreferCurrent: Boolean = false, // 路由起步：Android 恒 false（自动切换开关已移除；保留参数对齐 C API）
    val initialPlaybackDeviceId: Int = -1, // 起步目标设备（首流初始化前选定）：-1 = 未指定
    // ---- 播放窗口调优（高级页；毫秒口径，直落 C API v2）----
    // 原始值沿用 zero-init 惯例：**0 = 采用 core 默认值**（断流门槛的哨兵是 -1 =
    // auto）。发 JNI 前经 PlayoutDefaults 解析成有效值——v2 的 capacity 不接受 0，
    // 且显式 0 有各自语义（startup=0 = 只用几何地板、fixed=0 = 自适应），
    // 不能把"未设置"原样送进去。
    val startupTargetMs: Int = 0, // 起步 target 抬升（默认 11 ms）；只影响开播
    val stallPeakCapMs: Int = 0, // stall 峰值项上限（默认 44 ms）
    val stallPeakDecayMsPerSec: Double = 0.0, // stall 峰值衰减（默认 20 ms/s）；越小记得越久
    val stallThresholdMs: Int = PlayoutDefaults.STALL_THRESHOLD_AUTO_MS, // -1 = auto；0 = 关检测
    val fixedTargetMs: Int = 0, // 0 = 自适应；>0 = 固定毫秒 target（关闭自适应评估）
) {
    @Volatile
    private var handle: Long = 0


    /** 句柄已创建后 start() 是否已成功过（重入判定的依据）。 */
    @Volatile
    private var started = false

    /** 创建并启动（start 阻塞至 gRPC Connect 完成）。返回 0 = AQUA_OK；
     *  失败时 handle 处于 STOPPED 态，只能 destroy 重建。
     *
     *  重入语义：已成功启动过 → 幂等返回 OK；句柄存在但上次 start 失败 →
     *  **销毁旧句柄后重建**。
     *
     *  ⚠️ 不能对失败过的句柄再调 nativeStart：C API 契约是"start 失败的 handle
     *  进入 Stopped 态，**只能 destroy 重建**"，而 ClientRuntime 的
     *  `enter_starting()` 只接受从 Created 出发的迁移 —— 所以"重试 start"在契约上
     *  必然再失败一次，旧写法只是把同一个错误又报一遍。 */
    fun connect(): Int {
        if (handle != 0L) {
            if (started) return STATUS_OK
            // 上次 start 失败留下的句柄：先彻底销毁，下面按新句柄重建。
            AquaNative.nativeDestroy(handle)
            handle = 0L
            started = false
        }
        handle = createNativeHandle()
        if (handle == 0L) {
            Log.e(
                "AquaClient",
                "native create failed (capacity=${effectiveCapacityMs()}ms, " +
                    "startup=${effectiveStartupTargetMs()}ms, " +
                    "fixed=${effectiveFixedTargetMs()}ms, " +
                    "stallCap=${effectiveStallPeakCapMs()}ms, " +
                    "stallDecay=${effectiveStallPeakDecayMsPerSec()}ms/s, " +
                    "stallThreshold=${effectiveStallThresholdMs()}ms)",
            )
            return STATUS_CREATE_FAILED
        }
        val rc = AquaNative.nativeStart(handle)
        started = rc == STATUS_OK
        return rc
    }

    /**
     * 走 v2 毫秒入口创建句柄；只有 **native 方法不存在**（stale `.so`）时回退到
     * 旧 `nativeCreate`。
     *
     * 回退边界是刻意收窄的：`nativeCreateV2` 存在但返回 0（负载被拒 / 数值非法）
     * 说明本次配置有问题，回退到旧槽/包周期路径会**静默改变用户参数语义**，
     * 比明确失败更糟。`UnsatisfiedLinkError` 才代表"这台设备上的 libaqua.so 还是
     * 旧版、没有这个方法"，此时旧入口是唯一可用路径。
     */
    private fun createNativeHandle(): Long {
        return try {
            AquaNative.nativeCreateV2(
                rpcIp = rpcIp,
                rpcPort = rpcPort,
                clientName = clientName,
                heartbeatHandshakeIntervalMs = heartbeatHandshakeIntervalMs,
                playbackFramesPerBuffer = playbackFramesPerBuffer,
                udpForcePort = udpForcePort,
                logLevel = logLevel,
                playbackLowLatency = playbackLowLatency,
                playbackPreferCurrent = playbackPreferCurrent,
                initialDeviceId = initialPlaybackDeviceId,
                msPayload = msPayload(),
            )
        } catch (e: UnsatisfiedLinkError) {
            // 旧 .so 没有 nativeCreateV2：JNI 方法解析阶段抛出，旧入口仍可用。
            Log.w(
                "AquaClient",
                "nativeCreateV2 unavailable (stale libaqua.so?): ${e.message}; " +
                    "falling back to legacy nativeCreate with slot/packet playout config",
            )
            AquaNative.nativeCreate(
                rpcIp = rpcIp,
                rpcPort = rpcPort,
                clientName = clientName,
                // 旧入口的槽/包周期参数没有可靠的毫秒→槽换算（包时长随会话变），
                // 全部传 0 = 旧 C ABI 的 core 默认，避免把毫秒数误当槽数。
                jbCapacity = 0,
                heartbeatHandshakeIntervalMs = heartbeatHandshakeIntervalMs,
                playbackFramesPerBuffer = playbackFramesPerBuffer,
                udpForcePort = udpForcePort,
                logLevel = logLevel,
                playbackLowLatency = playbackLowLatency,
                playbackPreferCurrent = playbackPreferCurrent,
                initialDeviceId = initialPlaybackDeviceId,
                minTargetSlots = 0,
                stallPeakCap = 0.0,
                stallPeakDecayMsPerSec = 0.0,
                stallThresholdPackets = 0.0,
                underrunPenaltySlots = 0.0,
            )
        }
    }

    /** JNI v2 毫秒负载：[version, present_mask, 七个毫秒字段]。
     *  布局与封装校验见 `aqua_core/src/c_api/aqua_capi_jni_config.h`。
     *  App 总是显式发送全部七个字段（present=ALL）：未设置项已在
     *  [PlayoutDefaults] 解析成 core 默认，避免 legacy 字段回退参与。 */
    private fun msPayload(): DoubleArray = doubleArrayOf(
        MS_PAYLOAD_VERSION,
        MS_PRESENT_ALL.toDouble(),
        effectiveCapacityMs().toDouble(),
        effectiveStartupTargetMs().toDouble(),
        effectiveFixedTargetMs().toDouble(),
        0.0, // floor target：Android 不暴露（0 = off）
        effectiveStallPeakCapMs().toDouble(),
        effectiveStallPeakDecayMsPerSec(),
        effectiveStallThresholdMs().toDouble(),
    )

    fun effectiveCapacityMs(): Int = PlayoutDefaults.effectiveCapacityMs(capacityMs)

    fun effectiveStartupTargetMs(): Int = PlayoutDefaults.effectiveStartupTargetMs(startupTargetMs)

    fun effectiveStallPeakCapMs(): Int = PlayoutDefaults.effectiveStallPeakCapMs(stallPeakCapMs)

    fun effectiveStallPeakDecayMsPerSec(): Double =
        PlayoutDefaults.effectiveStallPeakDecayMsPerSec(stallPeakDecayMsPerSec)

    fun effectiveStallThresholdMs(): Int =
        PlayoutDefaults.effectiveStallThresholdMs(stallThresholdMs)

    fun effectiveFixedTargetMs(): Int = PlayoutDefaults.effectiveFixedTargetMs(fixedTargetMs)

    /** 停止（幂等）：停止 runtime、断开 gRPC、join 内部 IO 线程。 */
    fun stop() {
        if (handle != 0L) {
            AquaNative.nativeStop(handle)
            started = false
        }
    }

    /** 销毁句柄（隐式 stop）。 */
    fun destroy() {
        if (handle != 0L) {
            AquaNative.nativeDestroy(handle)
            handle = 0
            started = false
        }
    }

    fun state(): AquaRuntimeState =
        if (handle == 0L) AquaRuntimeState.CREATED
        else AquaRuntimeState.fromCode(AquaNative.nativeGetState(handle))

    /** 当前 audio 错误（错误通道，非诊断快照字段）：NONE = 当前无未恢复
     *  错误（成功的恢复事务会清零，不再残留）。 */
    fun lastAudioError(): AquaAudioError =
        if (handle == 0L) AquaAudioError.NONE
        else AquaAudioError.fromCode(AquaNative.nativeGetLastAudioError(handle))

    /** 音频错误事件纪元：错误每次变化（置位新值 / 恢复清零）递增。
     *  轮询方以 epoch 变化检测错误事件与"已恢复"。 */
    fun audioErrorEpoch(): Long =
        if (handle == 0L) 0L else AquaNative.nativeGetAudioErrorEpoch(handle)

    /**
     * 诊断快照；handle 无效时返回 null。
     *
     * 八个模块各自一次 JNI 调用：每个数组自带长度，加字段不会移动别的模块的下标。
     * 任一模块取不到（native 失败）就整体返回 null——宁可显示"正在收集数据"，
     * 也不显示半真半假的数字。
     */
    fun diagnostics(): AquaDiagnostics? {
        if (handle == 0L) return null
        // 旧 .so（改过 JNI 接口后没重建对应 flavor）会让下面任意一次调用抛
        // UnsatisfiedLinkError。那是**错误**不是**崩溃**：UI 本来就能处理"没有数据"，
        // 降级成"正在收集数据"远好于让用户看到一次闪退。
        return try {
            readGroups()
        } catch (e: UnsatisfiedLinkError) {
            Log.w("AquaClient", "native diagnostics unavailable (stale libaqua.so?): ${e.message}")
            null
        }
    }

    private fun readGroups(): AquaDiagnostics? {
        return AquaDiagnostics.fromGroups(
            state = AquaStateDiag.fromArray(AquaNative.nativeGetStateDiag(handle)),
            stream = AquaStreamDiag.fromArray(AquaNative.nativeGetStreamDiag(handle)),
            net = AquaNetDiag.fromArray(AquaNative.nativeGetNetDiag(handle)),
            jb = AquaJbDiag.fromArray(AquaNative.nativeGetJbDiag(handle)),
            jc = AquaJcDiag.fromArray(AquaNative.nativeGetJcDiag(handle)),
            playback = AquaPlaybackDiag.fromArray(AquaNative.nativeGetPlaybackDiag(handle)),
            ledger = AquaLedger.fromArray(AquaNative.nativeGetLedger(handle)),
            store = AquaStoreDiag.fromArray(AquaNative.nativeGetStoreDiag(handle)),
        )
    }

    /** 当前会话连接结果（音频契约）；尚未连接成功时返回 null。 */
    fun connectResult(): AquaConnectResult? {
        if (handle == 0L) return null
        val a = AquaNative.nativeGetConnectResult(handle) ?: return null
        if (a.size != 7) return null
        val address = AquaNative.nativeGetAdvertisedUdpAddress(handle) ?: return null
        val learnedAddress = AquaNative.nativeGetLearnedUdpAddress(handle) ?: ""
        return AquaConnectResult(
            sessionId = a[0].toLong() and 0xFFFFFFFFL,
            advertisedUdpAddress = address,
            advertisedUdpPort = a[1],
            encoding = AquaEncoding.fromCode(a[2]),
            channels = a[3],
            sampleRate = a[4],
            frameCount = a[5],
            learnedUdpAddress = learnedAddress,
            learnedUdpPort = a[6],
        )
    }

    /** 显式切换播放设备：deviceId = -1 跟随系统；否则为 Android 音频设备 id
     *  （AudioDeviceInfo.id，JNI 编码为 "android:N"）。同步执行完整候选链，
     *  返回 0 = 事务完成（含降级成功，结果看诊断 switchOutcome）；
     *  3 = 未连接；4 = 切换链耗尽等终态拒绝。须与生命周期同线程串行调用（经 Controller 的 executor）。 */
    fun setPlaybackDevice(deviceId: Int): Int =
        if (handle == 0L) ERR_NOT_CONNECTED
        else AquaNative.nativeSetPlaybackDevice(handle, deviceId)

    /** 设备集合变化推送：当前可选输出设备 id 全集（AudioDeviceInfo.id）。
     *  core 内部合并去抖 + 全部路由决策；调用方只转发快照。 */
    fun notifyDevicesChanged(deviceIds: IntArray) {
        if (handle != 0L) {
            AquaNative.nativeNotifyDevicesChanged(handle, deviceIds)
        }
    }

    /** 设备 id 对（requested = 请求设备，stream = 实际输出回读；
     *  "android:N" 格式，空串 = 无 / 未知）。 */
    fun playbackDeviceIds(): Pair<String, String>? =
        if (handle == 0L) null
        else AquaNative.nativeGetPlaybackDeviceIds(handle)
            ?.takeIf { it.size == 2 }
            ?.let { it[0] to it[1] }

    companion object {
        const val STATUS_OK = 0
        const val STATUS_CREATE_FAILED = -1

        // C API 错误码（AQUA_ERR_*）
        const val ERR_NOT_CONNECTED = 3
        const val ERR_SWITCH_FAILED = 4
    }
}
