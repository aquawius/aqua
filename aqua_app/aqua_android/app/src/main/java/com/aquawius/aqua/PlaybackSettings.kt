package com.aquawius.aqua

/**
 * 播放窗口参数（全部毫秒，与 CLI 的 `--*-ms` 同义）。
 *
 * 这些是**连接属性**：播放窗口在连接时构造，运行期不可切换，改完要重连。
 * 数值合法性由 core 在 start() 前统一校验；App 不复制一套区间规则，
 * 失败原因经 native 的 last_error 读回。
 */
data class PlaybackSettings(
    /** 环形缓冲容量（> 0）。默认 110 ms。 */
    val capacityMs: Int = 110,
    /** 起步 target 抬升项（>= 0；只影响开播）。默认 26 ms（Wi-Fi 档）。 */
    val startupTargetMs: Int = 26,
    /** 手工 target 硬下限（0 = off；仅 u64 精确媒体路径生效）。 */
    val floorTargetMs: Int = 0,
    /** stall 峰值项上限（ms；0 = 关闭峰值项，-1 = 策略默认 44）。 */
    val stallPeakCapMs: Int = 36,
    /** stall 峰值衰减（ms/s；0 = 永久保持）。 */
    val stallPeakDecayMsPerSec: Double = 10.0,
    /** stall 门（-1 = auto = max(5 × 包时长, 15ms)；0 = 关检测；> 0 = 精确毫秒门）。 */
    val stallThresholdMs: Int = -1,
    /** stall 事件触发评估的峰值阈值（ms；0 = 关闭事件触发）。 */
    val stallEventEvalThresholdMs: Int = 30,
    /** 两次事件评估的最小间隔（ms）。 */
    val stallEventEvalIntervalMs: Int = 1000,
    /** 掩盖总开关（PCM 渲染器 + Opus PLC；关 = 缺帧直接静音）。 */
    val concealment: Boolean = true,
    /** 接缝 crossfade（关 = 整包硬拼接）。 */
    val splice: Boolean = true,
    /** u64 ±300ppm / u16 ±1% 连续速率执行器（关 = 不修时钟漂移）。 */
    val rateControl: Boolean = true,
) {
    /**
     * 仅整理持久化/旧版本的容量与起步项：capacity 15..2000、
     * startup <= 2/3 capacity。floorTargetMs 原样保留，即使非法也交给 Core/last_error
     * 明确拒绝，避免 UI 显示一个值、连接却静默使用另一个值。
     * UI 拖动时的联动仍由 AquaController 负责。
     */
    fun sanitized(): PlaybackSettings {
        val capacity = capacityMs.coerceIn(15, 2000)
        val maxStartup = capacity * 2 / 3
        return copy(
            capacityMs = capacity,
            startupTargetMs = startupTargetMs.coerceIn(0, maxStartup),
        )
    }
}

/**
 * 延迟梯度预设：从左到右 = 延迟从小到大 / 网络从优良到恶劣。
 *
 * 每个预设都给全一组显式毫秒值（不再有“0 = core 默认”的哨兵）：core 默认值
 * 只在自定义模式的“恢复预设”里出现。容量/起步/断流上限从左到右单调不减，
 * 衰减单调不增。
 *
 * 取值依据（2026-11 实测，48 kHz；目标不是精确复刻单次轨迹，而是覆盖实测档位）：
 * - 干净 5GHz PCM2：target 12–53 ms，5 min 约 23 次 drop；5GHz 稳定档取
 *   capacity 219 / startup 50 / stall 58，给 C2 留抬升余量。
 * - 2.4GHz 默认 PCM2：target 72–76 ms、e2e ≈91 ms、5 min drop ≈7.6 s；
 *   Opus5：target ≈85 ms、e2e ≈100 ms。2.4GHz 稳定档取 320/90/60。
 * - 公网 5G：target 62–74 ms；弱网/200/300 ms 档逐级用更高水位换连续性，
 *   200 ms 起属于“延迟不再是约束”的实验档。
 * - 档位名只使用本版本的新名字，不为旧持久化值保留别名。
 */
enum class PlaybackPreset(
    val label: String,
    /** 档位说明：一段可读的描述，展示在预设滑块的灰色说明框里。 */
    val description: String,
    val capacityMs: Int,
    val startupTargetMs: Int,
    val stallPeakCapMs: Int,
    val stallPeakDecayMsPerSec: Double,
    /** 该预设的 target 持续下限；0 = 不强制。弱网档必须显式钉住，避免好网络下掉回低延迟。 */
    val floorTargetMs: Int,
) {
    ULTRA_LOW(
        label = "极低延迟",
        description = "容量 58 / 起步 11 / 断流上限 15 ms。仅适合干净局域网；20 ms 包长可能被拒。",
        capacityMs = 58,
        startupTargetMs = 11,
        stallPeakCapMs = 15,
        stallPeakDecayMsPerSec = 10.0,
        floorTargetMs = 0,
    ),
    LAN(
        label = "LAN",
        description = "容量 110 / 起步 18 / 断流上限 29 ms。有线或同网段直连。",
        capacityMs = 110,
        startupTargetMs = 18,
        stallPeakCapMs = 29,
        stallPeakDecayMsPerSec = 10.0,
        floorTargetMs = 0,
    ),
    WIFI_5G_LATENCY(
        label = "WiFi 5GHz 延迟优先",
        description = "容量 110 / 起步 26 / 断流上限 36 ms。干净 5GHz 的首选，优先低延迟。",
        capacityMs = 110,
        startupTargetMs = 26,
        stallPeakCapMs = 36,
        stallPeakDecayMsPerSec = 10.0,
        floorTargetMs = 0,
    ),
    WIFI_5G_STABLE(
        label = "WiFi 5GHz 稳定优先",
        description = "容量 219 / 起步 50 / 断流上限 58 ms。5GHz 仍偶发突发时，用更高水位换连续。",
        capacityMs = 219,
        startupTargetMs = 50,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
        floorTargetMs = 0,
    ),
    WIFI_24G_STABLE(
        label = "WiFi 2.4GHz 稳定优先",
        description = "容量 320 / 起步 90 / 断流上限 60 ms。2.4GHz 实测需要明显更高水位。",
        capacityMs = 320,
        startupTargetMs = 90,
        stallPeakCapMs = 60,
        stallPeakDecayMsPerSec = 5.0,
        floorTargetMs = 0,
    ),
    WAN(
        label = "公网",
        description = "容量 320 / 起步 110 / 断流上限 65 ms。跨地域、VPN、蜂窝网络。",
        capacityMs = 320,
        startupTargetMs = 110,
        stallPeakCapMs = 65,
        stallPeakDecayMsPerSec = 5.0,
        floorTargetMs = 0,
    ),
    WEAK(
        label = "弱网",
        description = "容量 400 / 起步 150 / target下限 150 / 断流上限 73 ms。移动网络边缘或拥塞 AP。",
        capacityMs = 400,
        startupTargetMs = 150,
        stallPeakCapMs = 73,
        stallPeakDecayMsPerSec = 5.0,
        floorTargetMs = 150,
    ),
    MS_200(
        label = "200 ms",
        description = "容量 438 / 起步 200 / target下限 200 / 断流上限 73 ms。能接受高延迟时使用。",
        capacityMs = 438,
        startupTargetMs = 200,
        stallPeakCapMs = 73,
        stallPeakDecayMsPerSec = 5.0,
        floorTargetMs = 200,
    ),
    HOSTILE(
        label = "恶劣",
        description = "容量 583 / 起步 250 / target下限 250 / 断流上限 88 ms。极差链路，延迟换连续，最后手段。",
        capacityMs = 583,
        startupTargetMs = 250,
        stallPeakCapMs = 88,
        stallPeakDecayMsPerSec = 3.0,
        floorTargetMs = 250,
    ),
    MS_300(
        label = "300 ms",
        description = "容量 700 / target下限 300 / 断流上限 100 ms。极限弱网；延迟不再作为约束。",
        capacityMs = 700,
        startupTargetMs = 300,
        stallPeakCapMs = 100,
        stallPeakDecayMsPerSec = 3.0,
        floorTargetMs = 300,
    ),
    ;

    /** 套用本预设：整组覆盖窗口/断流参数，保留三个播放开关。 */
    fun applyTo(base: PlaybackSettings): PlaybackSettings = PlaybackSettings(
        capacityMs = capacityMs,
        startupTargetMs = startupTargetMs,
        floorTargetMs = floorTargetMs,
        stallPeakCapMs = stallPeakCapMs,
        stallPeakDecayMsPerSec = stallPeakDecayMsPerSec,
        stallThresholdMs = -1,
        stallEventEvalThresholdMs = 30,
        stallEventEvalIntervalMs = 1000,
        concealment = base.concealment,
        splice = base.splice,
        rateControl = base.rateControl,
    )

    companion object {
        /** 产品默认档：干净 5GHz 优先低延迟；更差的链路向右移。 */
        val DEFAULT = WIFI_5G_LATENCY

        fun fromId(id: String?): PlaybackPreset =
            entries.firstOrNull { it.name == id } ?: DEFAULT
    }
}

/** 握手流偏好。实际生效的 codec / 打包时长 / 码率以服务端协商结果为准。 */
enum class CodecPreference(val code: Int, val label: String) {
    AUTO(-1, "自动"),
    PCM(0, "PCM"),
    OPUS(1, "Opus"),
    ;

    companion object {
        fun fromCode(code: Int): CodecPreference = entries.firstOrNull { it.code == code } ?: AUTO
        fun fromId(id: String?): CodecPreference = entries.firstOrNull { it.name == id } ?: AUTO
    }
}

/** 打包时长偏好（毫秒；0 = 不表态）。Opus 只接受 2.5/5/10/20；PCM 可更小。 */
enum class PacketPreference(val ms: Double, val label: String) {
    AUTO(0.0, "自动"),
    MS_2(2.0, "2 ms"),
    MS_2_5(2.5, "2.5 ms"),
    MS_5(5.0, "5 ms"),
    MS_10(10.0, "10 ms"),
    MS_20(20.0, "20 ms"),
    ;

    companion object {
        fun fromMs(ms: Double): PacketPreference =
            entries.firstOrNull { kotlin.math.abs(it.ms - ms) < 0.01 } ?: AUTO

        fun fromId(id: String?): PacketPreference =
            entries.firstOrNull { it.name == id } ?: AUTO

        /** 2 ms 只有显式选择 PCM 时才安全；Opus 与“自动”都可能落到 Opus。 */
        fun optionsFor(codec: CodecPreference): List<PacketPreference> =
            if (codec == CodecPreference.PCM) entries else entries.filter { it != MS_2 }
    }
}

/** 流协商偏好（连接属性）：codec / 打包时长 / Opus 码率。 */
data class StreamSettings(
    val codec: CodecPreference = CodecPreference.AUTO,
    val packet: PacketPreference = PacketPreference.AUTO,
    /** 0 = 不表态（服务端用默认 160 kbps）；仅 Opus 有意义。 */
    val opusKbps: Int = 0,
) {
    companion object {
        /** 游戏音频常用档位（含自动共 10 项），最高 320 kbps。 */
        val OPUS_BITRATES = listOf(0, 32, 64, 80, 96, 128, 160, 192, 256, 320)

        fun opusBitrateLabel(kbps: Int): String = if (kbps == 0) "自动" else "$kbps kbps"
    }
}
