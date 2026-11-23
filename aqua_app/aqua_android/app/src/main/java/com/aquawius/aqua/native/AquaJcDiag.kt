package com.aquawius.aqua.native

/**
 * 旧抖动缓冲决策层（模块化诊断，契约同 [AquaLedger]）。
 *
 * `raw[0]` = 本组字段数。槽数/毫秒量都放大 1000 上线，这里除回 1000。
 * 注意 `tailP99Ms` 为负 = 尾部窗口未满（不是"零抖动"）。
 *
 * **只有部分字段有数据源**：C API 当前只填 adaptive / geometricFloorSlots /
 * tailP99Ms / tailSamples / stallEvents / stallPeakMs / lastStallGapMs /
 * arrivalIntervalMs（对应 `aqua_client_get_jc_diag` 的搬运）。desired/min/max、
 * marginSource、path、floor/cap bound、underrunPenalty、dwell/fall、水位带、
 * concealRun/underrunRun、effectiveMin/inStorm/stallPeakCap/fallRate 均无来源，
 * 恒 0——不要当真实值展示（主页已移除这些行）；恢复它们需要新的控制状态来源。
 */
class AquaJcDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    val adaptive: Int get() = intAt(1)
    val desiredSlots: Int get() = intAt(2)
    val minSlots: Int get() = intAt(3)
    val maxSlots: Int get() = intAt(4)
    val marginSource: Int get() = intAt(5)
    val path: Int get() = intAt(6)
    val floorBound: Int get() = intAt(7)
    val capBound: Int get() = intAt(8)
    val underrunPenalty: Double get() = valueAt(9) / 1000.0
    val dwellRemainingMs: Double get() = valueAt(10) / 1000.0
    val fallRoomSlots: Double get() = valueAt(11) / 1000.0
    val geometricFloorSlots: Int get() = intAt(12)
    val tailP99Ms: Double get() = valueAt(13) / 1000.0
    val tailSamples: Long get() = longAt(14)
    val tailMarginSlots: Double get() = valueAt(15) / 1000.0
    val stallEvents: Long get() = longAt(16)
    val stallPeakMs: Double get() = valueAt(17) / 1000.0
    val lastStallGapMs: Double get() = valueAt(18) / 1000.0
    val arrivalIntervalMs: Double get() = valueAt(19) / 1000.0
    val bandWarningLow: Int get() = intAt(20)
    val bandNormalLow: Int get() = intAt(21)
    val bandNormalHigh: Int get() = intAt(22)
    val bandWarningHigh: Int get() = intAt(23)
    val concealRunSlots: Int get() = intAt(24)
    val underrunRunSlots: Int get() = intAt(25)
    val effectiveMinSlots: Int get() = intAt(26)
    val inStorm: Boolean get() = intAt(27) != 0
    val lastStallMarginSlots: Double get() = valueAt(28) / 1000.0
    val stallPeakCapSlots: Double get() = valueAt(29) / 1000.0
    val fallRateSlotsPerSec: Double get() = valueAt(30) / 1000.0

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    private fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    private fun valueAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() else 0.0

    companion object {
        /** 与 C 头 AQUA_JC_DIAG_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 31

        fun fromArray(raw: LongArray?): AquaJcDiag =
            if (raw == null) AquaJcDiag(LongArray(0)) else AquaJcDiag(raw)
    }
}
