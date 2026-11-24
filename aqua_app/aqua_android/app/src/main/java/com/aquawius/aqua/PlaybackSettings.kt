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
    /** 固定 target（0 = 自适应；> 0 时关闭自适应评估，必须 < capacity − 20 ms）。 */
    val fixedTargetMs: Int = 0,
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
    /** ±1% 连续速率执行器（关 = 不修时钟漂移）。 */
    val rateControl: Boolean = true,
)

/**
 * 延迟梯度预设：从左到右 = 延迟从小到大 / 网络从优良到恶劣。
 *
 * 每个预设都给全一组显式毫秒值（不再有“0 = core 默认”的哨兵）：core 默认值
 * 只在自定义模式的“恢复预设”里出现。容量/起步/断流上限从左到右单调不减，
 * 衰减单调不增。
 */
enum class PlaybackPreset(
    val label: String,
    val hint: String,
    val capacityMs: Int,
    val startupTargetMs: Int,
    val stallPeakCapMs: Int,
    val stallPeakDecayMsPerSec: Double,
) {
    ULTRA_LOW("极低延迟", "容量 58｜起步 11｜断流上限 15 ms", 58, 11, 15, 10.0),
    LAN("LAN", "起步 18｜断流上限 29 ms", 110, 18, 29, 10.0),
    WIFI("Wi-Fi", "默认：起步 26｜断流上限 36 ms", 110, 26, 36, 10.0),
    WIFI_SMOOTH("Wi-Fi 稳定", "起步 33｜断流上限 44 ms", 110, 33, 44, 10.0),
    WIFI_CROWDED("Wi-Fi 拥挤", "起步 44｜断流上限 51 ms", 110, 44, 51, 10.0),
    WAN("公网", "容量 219｜起步 44｜断流上限 58 ms", 219, 44, 58, 5.0),
    WEAK("弱网", "容量 292｜起步 117｜断流上限 58 ms", 292, 117, 58, 5.0),
    HOSTILE("恶劣", "容量 583｜起步 292｜断流上限 88 ms", 583, 292, 88, 3.0),
    ;

    /** 套用本预设：整组覆盖窗口/断流参数，保留三个播放开关。 */
    fun applyTo(base: PlaybackSettings): PlaybackSettings = PlaybackSettings(
        capacityMs = capacityMs,
        startupTargetMs = startupTargetMs,
        fixedTargetMs = 0,
        floorTargetMs = 0,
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
        /** 产品默认档：手机 + 家用路由器实测到达空隙 p90 ≈ 24.5 ms。 */
        val DEFAULT = WIFI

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

/** 打包时长偏好（毫秒；0 = 不表态）。Opus 只接受 2.5/5/10/20，PCM 服务端可协商。 */
enum class PacketPreference(val ms: Double, val label: String) {
    AUTO(0.0, "自动"),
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
    }
}

/** 流协商偏好（连接属性）：codec / 打包时长 / Opus 码率。 */
data class StreamSettings(
    val codec: CodecPreference = CodecPreference.AUTO,
    val packet: PacketPreference = PacketPreference.AUTO,
    /** 0 = 不表态（服务端用默认 64 kbps）；仅 Opus 有意义。 */
    val opusKbps: Int = 0,
) {
    companion object {
        val OPUS_BITRATES = listOf(0, 32, 48, 64, 96, 128, 192)

        fun opusBitrateLabel(kbps: Int): String = if (kbps == 0) "自动" else "$kbps kbps"
    }
}
