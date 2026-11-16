package com.aquawius.aqua.native

/**
 * 抖动缓冲分组（模块化诊断，契约同 [AquaLedger]）。
 *
 * `raw[0]` = 本组字段数。毫秒量以**微秒**上线（除回 1000）；比值类
 * （waterLevel / underrunRatio / fillDuty / dropDuty / rateRatio）放大 1e6 保精度，
 * 这里除回 1e6。解码耗时本来就是微秒，原样读。
 */
class AquaJbDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    val anchored: Int get() = intAt(1)
    val waterLevel: Double get() = valueAt(2) / 1_000_000.0
    val leadSlots: Int get() = intAt(3)
    val leadMs: Double get() = valueAt(4) / 1000.0
    val targetSlots: Int get() = intAt(5)
    val targetMs: Double get() = valueAt(6) / 1000.0
    val capacitySlots: Int get() = intAt(7)
    val packetMs: Double get() = valueAt(8) / 1000.0
    val usedSlots: Int get() = intAt(9)
    val playoutAgeMs: Double get() = valueAt(10) / 1000.0
    val playoutAgeP99Ms: Double get() = valueAt(11) / 1000.0
    val e2eMs: Double get() = valueAt(12) / 1000.0
    val rateRatio: Double get() = valueAt(13) / 1_000_000.0
    val decodeMeanUs: Double get() = valueAt(14)
    val decodeP99Us: Double get() = valueAt(15)
    val playSequence: Long get() = longAt(16)
    val highestReceivedSequence: Long get() = longAt(17)
    val underrunEvents: Long get() = longAt(18)
    val underrunFrames: Long get() = longAt(19)
    val maxConsecutiveUnderrunSlots: Long get() = longAt(20)
    val concealedSlots: Long get() = longAt(21)
    val concealedSaturatedSlots: Long get() = longAt(22)
    val underrunRatio: Double get() = valueAt(23) / 1_000_000.0
    val fillDuty: Double get() = valueAt(24) / 1_000_000.0
    val dropDuty: Double get() = valueAt(25) / 1_000_000.0
    val pushAccepted: Long get() = longAt(26)
    val pushRejected: Long get() = longAt(27)
    val pushRejectedLate: Long get() = longAt(28)
    val pullCalls: Long get() = longAt(29)
    val pullFrames: Long get() = longAt(30)
    val pullSilenceFrames: Long get() = longAt(31)
    val fillEpisodes: Long get() = longAt(32)
    val fillCorrectedSlots: Long get() = longAt(33)
    val dropEpisodes: Long get() = longAt(34)
    val dropSkippedSlots: Long get() = longAt(35)
    val spliceEvents: Long get() = longAt(36)
    val reanchorCount: Long get() = longAt(37)
    val episodeState: Int get() = intAt(38)
    val consecutiveSilenceFrames: Long get() = longAt(39)
    val maxSilenceRunFrames: Long get() = longAt(40)
    val concealEnabled: Int get() = intAt(41)
    val concealMaxSlots: Int get() = intAt(42)
    val startupSlots: Int get() = intAt(43)
    val initialTargetSlots: Int get() = intAt(44)

    // ---- 尾部：序列跟踪 / reanchor 的代价与原因 / splice 开关 ----
    val oldestReceivedSequence: Long get() = longAt(45)
    val reanchorDroppedSlots: Long get() = longAt(46)
    val reanchorDroppedLast: Int get() = intAt(47)
    val reanchorReason: Int get() = intAt(48)
    val spliceEnabled: Boolean get() = intAt(49) != 0
    val spliceXfadeFrames: Int get() = intAt(50)
    val reanchorRequests: Long get() = longAt(51)
    val reanchorCancels: Long get() = longAt(52)
    val reanchorSanityRejections: Long get() = longAt(53)
    val lastReanchorSequence: Long get() = longAt(54)
    val reanchorPending: Boolean get() = intAt(55) != 0
    val pushRejectedSlotBusy: Long get() = longAt(56)
    val pushRejectedInvalid: Long get() = longAt(57)
    val pushRejectedSanity: Long get() = longAt(58)
    val lateUsefulPackets: Long get() = longAt(59)
    val reanchorTargetSequence: Long get() = longAt(60)
    /** P1.0a：已接受 u64 包的最大 media_frame（relative exact media）。 */
    val mediaFrontier: Long get() = longAt(61)

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    private fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    private fun valueAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() else 0.0

    companion object {
        /** 与 C 头 AQUA_JB_DIAG_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 62

        fun fromArray(raw: LongArray?): AquaJbDiag =
            if (raw == null) AquaJbDiag(LongArray(0)) else AquaJbDiag(raw)
    }
}
