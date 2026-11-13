package com.aquawius.aqua.native

/**
 * 播放执行分组（模块化诊断，契约同 [AquaLedger]）。
 *
 * `raw[0]` = 本组字段数。全是计数/帧数，无时间量放大。
 * 注意 `emptyEventSkips` **不是**欠载：缓冲满意味着我们跑在设备前面。
 */
class AquaPlaybackDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    val pullCalls: Long get() = longAt(1)
    val pullFrames: Long get() = longAt(2)
    val pullSilenceFrames: Long get() = longAt(3)
    val formatStageOverflows: Long get() = longAt(4)
    val staleEventsDropped: Long get() = longAt(5)
    val emptyEventSkips: Long get() = longAt(6)
    val catchupFrames: Int get() = intAt(7)
    val catchupFramesMax: Int get() = intAt(8)
    val callbackFrames: Int get() = intAt(9)
    val sampleRateAdjusted: Int get() = intAt(10)
    val callbackCostNs: Long get() = longAt(11)
    val callbackCostMaxNs: Long get() = longAt(12)
    val callbackOverruns: Long get() = longAt(13)

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    private fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    companion object {
        /** 与 C 头 AQUA_PLAYBACK_DIAG_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 14

        fun fromArray(raw: LongArray?): AquaPlaybackDiag =
            if (raw == null) AquaPlaybackDiag(LongArray(0)) else AquaPlaybackDiag(raw)
    }
}
