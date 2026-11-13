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
    /** 一个「槽」的毫秒数 = 每包帧数 F ÷ 采样率。JB 所有槽数刻度**唯一的**换算基准，
     *  它**随会话格式变**（采样率 / 声道 / F 都由服务端按格式选定），所以 UI 里任何
     *  槽→毫秒的换算都必须用它 —— 写死 3.65 只在默认格式（48kHz、175 帧）下才成立。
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
 * JB 参数的延迟梯度预设：滑块从左到右 = 延迟从小到大 / 网络从优良到恶劣。
 * 取值参考 aqua_core/doc/jitter_buffer_control_design.md §9.1 的推荐起点，
 * 并按"低延迟模式"这一默认配置定标（非低延迟模式设备取数更大，需要更右侧的档）。
 *
 * **0 = 采用 core 默认值**：预设只写"需要偏离默认"的项，其余留 0——这样 core
 * 默认值随版本演进时，预设不会被冻结成一份过期的显式旧值。（例外与理由见本文末
 * 那两段。）
 *
 * `hint` 是滑块下方的短说明（一句话），统一写「下限 …｜上限 …」两个数（上限 = 2/3 ×
 * 容量的结构上限），这样相邻两档能直接对比；断流余量、记忆时长等机制差异写在 `summary` 里。
 *
 * **排序约束（五条轴一起单调，"越右越抗网络"）**：容量、minTargetSlots、
 * stallPeakCapSlots、underrunPenaltySlots 从左到右单调**不减**，
 * stallPeakDecayMsPerSec 单调**不增**（记得越久）。任一出现回落，用户拖动滑块时就会遇到
 * "往右拖反而更低延迟 / 更弱保护"的自相矛盾档位（实测 LAN/50ms/公网三档曾违反此约束，
 * 2026-09-16 又修了「Wi-Fi 拥挤」与「公网」取值全同）。
 * 另有一条硬约束：**下限 ≤ 2/3 × 容量**——否则下限会被结构上限悄悄夹住、拖了不生效
 * （见 configuration_reference.md §6 的「最低水位 ↔ 缓冲容量」双向绑定）。
 *
 * **为什么每个档位都把 stall 两项写死**（2026-10）：core 的
 * `JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS` / `JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC`
 * 也在调优，但 App 的档位是一条**已标定好的阶梯**——留空跟随 core 会让下一次
 * core 调参悄悄改掉档位语义（本次若让 LAN 跟随，它的 cap 会从 8 漂到 12 而 WIFI
 * 仍是 10，直接破坏上面的"单调不减"约束）。所以这里一律显式固化：core 怎么变
 * 都与 App 无关；要让某个档位换用 core 的新值，改对应的那一行即可。
 * 当前取值：cap 4/8/10/12/14/16/16/16/16/20/24，decay 10/10/10/10/10/5/5/5/5/5/3
 * —— 左侧五档（极低延迟 / LAN / Wi-Fi 三档）用 10ms/s，公网族（公网 / 50ms / 100ms /
 * 弱网 / 200ms）用 5ms/s、恶劣档 3ms/s：**空口拥塞是瞬时的**（重传、AP 排队，一次几十毫秒），
 * 不该换来几分钟的高水位；公网 / VPN / 蜂窝的断流**稀疏但反复**，值得跨 stall 记住。
 * 未写出的字段按 0 = 跟随 core 处理。⚠️ **容量也是五条单调轴之一**，所以严格按
 * configuration_reference.md §6 的规矩它也该显式固化；目前 LAN / Wi-Fi 三档是靠
 * "core 默认容量 30 恰好夹在 ULTRA_LOW 的 16 与 WAN 的 60 之间"这个巧合维持单调的。
 * core 一旦把 `JB_DEFAULT_CAPACITY_SLOTS` 上调过 60，这四档的有效容量会集体漂移并
 * 反超 WAN 档 —— 要让阶梯对 core 免疫，就把这四档的容量也写死 30
 * （`known_issue.md` §32 记的正是"阶梯没有机器守护"）。改档位后请重新校验五条轴单调。
 *
 * 注意 **cap 不追随 core 默认值**：LAN / WIFI 的 8 / 10 低于 core 现在的 12 是刻意的
 * （阶梯上要给右侧档位留出空间）。不要把 WIFI 的 10 改成 12 —— 那会与「Wi-Fi 稳定优先」
 * 的 cap 撞值，两档就只剩 minTargetSlots 一个差别了。
 */
enum class JbPreset(
    val label: String,
    val hint: String,
    val summary: String,
    val jbCapacity: Int = 0,
    val minTargetSlots: Int = 0,
    val stallPeakCapSlots: Double = 0.0,
    val stallPeakDecayMsPerSec: Double = 0.0,
    val stallThresholdPackets: Double = 0.0,
    val underrunPenaltySlots: Double = 0.0,
) {
    ULTRA_LOW(
        label = "极低延迟",
        hint = "下限 几何地板（≥3 槽）｜上限 10 槽（约 36ms）",
        summary = "容量 16 槽 → 上限 10 槽（约 36ms），断流应对余量 4 槽（约 15ms）。\n" +
                "下限不写死，跟随几何地板（设备而定，≥3 槽 ≈ 11ms）：这是当前回放几何下压不下去的线。\n" +
                "适用于局域网内的实时对讲与游戏语音。网络条件劣化时欠载概率上升，" +
                "此时应选择右侧相邻档位。",
        jbCapacity = 16,
        stallPeakCapSlots = 4.0,
        stallPeakDecayMsPerSec = 10.0,
    ),
    LAN(
        label = "LAN",
        hint = "有线：下限 5 槽（约 18ms）｜上限 20 槽（约 73ms）",
        summary = "同网段有线 / 机房直连：stall ≈ 0，网络干净时水位自己压到几何地板。\n" +
                "下限 5 槽（约 18ms）只比 core 默认多一层保险（NIC 中断聚合、交换机缓存的偶发小间隙），\n" +
                "不断流记忆、不加余量 —— 有线链路不需要为 p99 垫水位。若此档仍欠载，先查网卡 / 交换机 /\n" +
                "发送端调度，而不是往右拖滑块。",
        minTargetSlots = 5,
        stallPeakCapSlots = 8.0,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI(
        label = "Wi-Fi",
        hint = "默认：下限 7 槽（约 26ms）｜上限 20 槽（约 73ms）",
        summary = "手机默认档：日常 Wi-Fi 到达空隙 p50 ≈ 20ms、p90 ≈ 24.5ms，\n" +
                "下限 7 槽（约 26ms）盖住 p90；断流应对余量 10 槽（约 36ms）兜偶发的 40ms 级空隙，\n" +
                "记忆衰减保持 10ms/s（空口拥塞是瞬时的，一次事故不该换来几分钟的高水位）。\n" +
                "与右侧「稳定优先」的区别就是少 2 槽下限、少 2 槽余量 —— 网络好时水位能压更低，\n" +
                "代价是 p99 空隙会先触发 concealment。欠载归零请右移一档。",
        minTargetSlots = 7,
        stallPeakCapSlots = 10.0,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI_SMOOTH(
        label = "Wi-Fi 稳定优先",
        hint = "推荐起点：下限 9 槽（约 33ms）｜上限 20 槽（约 73ms）",
        summary = "实测驱动的一档（软路由 / 家用 AP 的 Wi-Fi）：到达空隙中位数 20ms、\n" +
                "99 分位 29ms、偶发 40ms 以上。把水位下限锁在 9 槽（约 33ms）直接覆盖 99 分位空隙，\n" +
                "断流应对余量抬到 12 槽（约 44ms），实测可把欠载压到接近零；上限仍是 20 槽（约 73ms）。\n" +
                "代价是网络好转时水位也不会低于 33ms —— 要更低延迟请退回左侧档位。",
        minTargetSlots = 9,
        stallPeakCapSlots = 12.0,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI_CROWDED(
        label = "Wi-Fi 拥挤",
        hint = "下限 12 槽（约 44ms）｜上限 20 槽（约 73ms）",
        summary = "同一条局域网，但空口在抢：下限抬到 12 槽（约 44ms）覆盖更差的分位，\n" +
                "断流应对余量 14 槽（约 51ms）。为什么只比上一档多 2 槽、而不取公网档的 16：\n" +
                "Wi-Fi 的拥塞是瞬时的（空口重传、AP 排队），一次事故不该换来几分钟的高水位，\n" +
                "所以记忆衰减仍是 10ms/s（一次 300ms 断流约 30s 后余量开始回落）。\n" +
                "上限仍是 20 槽（约 73ms）；要更大上限、更久记忆请用右侧「公网」。",
        minTargetSlots = 12,
        stallPeakCapSlots = 14.0,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WAN(
        label = "公网",
        hint = "下限 12 槽（约 44ms）｜上限 40 槽（约 146ms）",
        summary = "跨地域 / VPN / 4G-5G：容量 60 槽 → 上限 40 槽（约 146ms）容纳持续抖动，\n" +
                "下限同为 12 槽（约 44ms），断流应对余量 16 槽（约 58ms）覆盖常态化长间隙，\n" +
                "记忆衰减放慢到 5ms/s（同样一次 300ms 断流要约 60s 才回落，比 Wi-Fi 档久一倍）。\n" +
                "与「Wi-Fi 拥挤」的差别正在这三处：上限翻倍、余量多 2 槽、记忆久一倍。",
        jbCapacity = 60,
        minTargetSlots = 12,
        stallPeakCapSlots = 16.0,
        stallPeakDecayMsPerSec = 5.0,
    ),
    MS_50(
        label = "50 ms",
        hint = "下限 14 槽（约 51ms）｜上限 40 槽（约 146ms）",
        summary = "给水位划一条 50ms 的下限（14 槽；容量 60 槽 → 上限 40 槽 ≈ 146ms），\n" +
                "断流应对余量 16 槽（约 58ms）。适用于抖动中等且不希望延迟进一步下探的场景。\n" +
                "设定下限后，即使网络状况良好水位也不会低于该值，以固定延迟换取稳定性。",
        jbCapacity = 60,
        minTargetSlots = 14,
        stallPeakCapSlots = 16.0,
        stallPeakDecayMsPerSec = 5.0,
    ),
    MS_100(
        label = "100 ms",
        hint = "下限 27 槽（约 98ms）｜上限 40 槽（约 146ms）",
        summary = "在公网档之上把水位下限抬到 27 槽（约 98ms）：相比依赖欠载反馈逐次抬升，\n" +
                "直接设定下限可减少恢复过程中的欠载次数。上限 40 槽（约 146ms），断流应对余量 16 槽。\n" +
                "适用于公网且对端时钟漂移较明显的链路。",
        jbCapacity = 60,
        minTargetSlots = 27,
        stallPeakCapSlots = 16.0,
        stallPeakDecayMsPerSec = 5.0,
    ),
    WEAK(
        label = "弱网",
        hint = "下限 32 槽（约 117ms）｜上限 53 槽（约 193ms）",
        summary = "移动网络边缘 / 拥塞 AP：容量 80 槽（上限 53 槽 ≈ 193ms），下限 32 槽（约 117ms），\n" +
                "断流应对余量 16 槽，并把「卡顿后加固步长」翻倍到 2 槽 —— 散点丢包只把到达间隔拉到约 2 个\n" +
                "包周期，远低于断流判定门槛，断流应对项基本看不见它们，只能靠这条闭环补偿。",
        jbCapacity = 80,
        minTargetSlots = 32,
        stallPeakCapSlots = 16.0,
        stallPeakDecayMsPerSec = 5.0,
        underrunPenaltySlots = 2.0,
    ),
    MS_200(
        label = "200 ms",
        hint = "下限 55 槽（约 201ms）｜上限 80 槽（约 292ms）",
        summary = "容量 120 槽、水位下限 55 槽（约 201ms）：上限 80 槽（约 292ms）、断流应对余量 20 槽，\n" +
                "并把「卡顿后加固步长」也设为 2 槽（与「弱网」齐平：档位越靠右，散点丢包越不该\n" +
                "指望人去抖滑块）。持续劣化的链路用它换连续播放，代价为固定延迟显著增加。",
        jbCapacity = 120,
        minTargetSlots = 55,
        stallPeakCapSlots = 20.0,
        stallPeakDecayMsPerSec = 5.0,
        underrunPenaltySlots = 2.0,
    ),
    HOSTILE(
        label = "恶劣",
        hint = "下限 80 槽（约 292ms）｜上限 106 槽（约 386ms）",
        summary = "最后一档：容量 160 槽（上限 106 槽 ≈ 386ms），下限 80 槽，断流应对余量 24 槽、\n" +
                "记忆衰减 3ms/s、卡顿加固 3 槽。\n" +
                "适用于链路质量极差、以播放连续性优先于实时性的场景（如弱信号下的单向收听）。" +
                "若该档位仍无法满足，则已超出参数可调节范围。",
        jbCapacity = 160,
        minTargetSlots = 80,
        stallPeakCapSlots = 24.0,
        stallPeakDecayMsPerSec = 3.0,
        underrunPenaltySlots = 3.0,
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
    val jbCapacity: Int = 0,       // 0 = core 默认 30 slots
    val heartbeatHandshakeIntervalMs: Int = 0,         // 0 = core 默认 1000ms
    val playbackFramesPerBuffer: Int = 0, // 0 = backend 自适应（设计决议）
    val udpForcePort: Int = 0,            // 0 = 采用 server 通告
    val logLevel: Int = -1,               // -1 = 保持进程当前级别
    val playbackLowLatency: Boolean = true, // Android AAudio: true = LOW_LATENCY + SHARED, false = NONE + SHARED
    val playbackPreferCurrent: Boolean = false, // 路由起步：Android 恒 false（自动切换开关已移除；保留参数对齐 C API）
    val initialPlaybackDeviceId: Int = -1, // 起步目标设备（首流初始化前选定）：-1 = 未指定
    // ---- JB 自适应调优（高级页；与 CLI --jb-* 同名项对齐）----
    // 全部沿用 C API 的 zero-init 惯例：**0.0 / 0 = 采用 core 默认值**。
    // 参数含义与调整方向见 aqua_core/doc/configuration_reference.md §5.1。
    val minTargetSlots: Int = 0, // target 硬下限（默认 3 槽）；只能抬高，几何地板无条件托底
    val stallPeakCapSlots: Double = 0.0, // stall 峰值项上限（默认 12.0 槽 = 44ms）
    val stallPeakDecayMsPerSec: Double = 0.0, // stall 峰值衰减（默认 5.0 ms/s）；越小记得越久
    val stallThresholdPackets: Double = 0.0, // stall 门阈值（默认 5.0 个包周期）
    val underrunPenaltySlots: Double = 0.0, // 每次欠载抬升下限（默认 1.0 槽）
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
        handle = AquaNative.nativeCreate(
            rpcIp = rpcIp,
            rpcPort = rpcPort,
            clientName = clientName,
            jbCapacity = jbCapacity,
            heartbeatHandshakeIntervalMs = heartbeatHandshakeIntervalMs,
            playbackFramesPerBuffer = playbackFramesPerBuffer,
            udpForcePort = udpForcePort,
            logLevel = logLevel,
            playbackLowLatency = playbackLowLatency,
            playbackPreferCurrent = playbackPreferCurrent,
            initialDeviceId = initialPlaybackDeviceId,
            minTargetSlots = minTargetSlots,
            stallPeakCap = stallPeakCapSlots,
            stallPeakDecayMsPerSec = stallPeakDecayMsPerSec,
            stallThresholdPackets = stallThresholdPackets,
            underrunPenaltySlots = underrunPenaltySlots,
        )
        if (handle == 0L) return STATUS_CREATE_FAILED
        val rc = AquaNative.nativeStart(handle)
        started = rc == STATUS_OK
        return rc
    }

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
     * 七个模块各自一次 JNI 调用：每个数组自带长度，加字段不会移动别的模块的下标。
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
