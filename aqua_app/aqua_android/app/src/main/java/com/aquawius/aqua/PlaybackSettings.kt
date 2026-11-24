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
    /** 档位说明：一段可读的描述，展示在预设滑块的灰色说明框里。 */
    val description: String,
    val capacityMs: Int,
    val startupTargetMs: Int,
    val stallPeakCapMs: Int,
    val stallPeakDecayMsPerSec: Double,
) {
    ULTRA_LOW(
        label = "极低延迟",
        description = "容量 58 ms、起步 11 ms、断流上限 15 ms。面向同一局域网内的实时对讲与游戏语音；" +
            "注意 10/20 ms 包长下容量不足 4 槽，连接会被 core 拒绝。",
        capacityMs = 58,
        startupTargetMs = 11,
        stallPeakCapMs = 15,
        stallPeakDecayMsPerSec = 10.0,
    ),
    LAN(
        label = "LAN",
        description = "容量 110 ms、起步 18 ms、断流上限 29 ms。适合同网段有线或机房直连：" +
            "起步只比 core 默认多一层保险，网络干净时水位会自己压到几何地板。",
        capacityMs = 110,
        startupTargetMs = 18,
        stallPeakCapMs = 29,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI(
        label = "Wi-Fi",
        description = "容量 110 ms、起步 26 ms、断流上限 36 ms。手机 + 家用路由器的默认档：" +
            "起步覆盖日常 Wi-Fi 到达空隙的 p90，断流上限兜住偶发 40 ms 级空隙。",
        capacityMs = 110,
        startupTargetMs = 26,
        stallPeakCapMs = 36,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI_SMOOTH(
        label = "Wi-Fi 稳定",
        description = "容量 110 ms、起步 33 ms、断流上限 44 ms。实测驱动的稳定档：" +
            "起步覆盖 99 分位到达空隙，欠载更少；代价是网络好转时水位也不会低于 33 ms。",
        capacityMs = 110,
        startupTargetMs = 33,
        stallPeakCapMs = 44,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WIFI_CROWDED(
        label = "Wi-Fi 拥挤",
        description = "容量 110 ms、起步 44 ms、断流上限 51 ms。空口拥塞时使用：" +
            "更高的起步与上限覆盖更差分位；衰减保持 10 ms/s，避免一次事故长期抬高水位。",
        capacityMs = 110,
        startupTargetMs = 44,
        stallPeakCapMs = 51,
        stallPeakDecayMsPerSec = 10.0,
    ),
    WAN(
        label = "公网",
        description = "容量 219 ms、起步 44 ms、断流上限 58 ms。跨地域、VPN、4G-5G：" +
            "容量容纳持续抖动，记忆衰减放慢到 5 ms/s，让水位在两次风暴之间留得住。",
        capacityMs = 219,
        startupTargetMs = 44,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
    ),
    WEAK(
        label = "弱网",
        description = "容量 292 ms、起步 117 ms、断流上限 58 ms。移动网络边缘或拥塞 AP：" +
            "用更高水位换连续播放，代价是固定延迟明显增加。",
        capacityMs = 292,
        startupTargetMs = 117,
        stallPeakCapMs = 58,
        stallPeakDecayMsPerSec = 5.0,
    ),
    HOSTILE(
        label = "恶劣",
        description = "容量 583 ms、起步 292 ms、断流上限 88 ms、衰减 3 ms/s。" +
            "链路极差、以连续性优先于实时性的场景；若仍无法连续播放，已超出参数可调范围。",
        capacityMs = 583,
        startupTargetMs = 292,
        stallPeakCapMs = 88,
        stallPeakDecayMsPerSec = 3.0,
    ),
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

        /** Opus 的产品档位不包含 2 ms；其余 codec（含自动）显示完整菜单。 */
        fun optionsFor(codec: CodecPreference): List<PacketPreference> =
            if (codec == CodecPreference.OPUS) entries.filter { it != MS_2 } else entries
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
