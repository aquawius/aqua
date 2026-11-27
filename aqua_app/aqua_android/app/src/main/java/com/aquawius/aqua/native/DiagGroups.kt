package com.aquawius.aqua.native

/**
 * 五个模块化诊断分组的解码器。契约：
 * - 每个数组 `raw[0]` = 本组字段数（与 C 头 `AQUA_*_FIELD_COUNT` 一致）；
 * - 时间量（ms）以**微秒**上线，这里除回 1000；比值 ×1e6，这里除回 1e6；
 * - 计数 / 枚举 / 帧数原值。
 *
 * 分组边界就是 C 结构体的声明顺序；加字段只影响本组与这里的解码。
 */
abstract class DiagGroup(private val raw: LongArray, private val expected: Int) {
    val isUsable: Boolean = raw.size >= expected && raw[0].toInt() == expected

    protected fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    protected fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    /** 毫秒（线上微秒）。 */
    protected fun msAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() / 1000.0 else 0.0

    /** 比值（线上 ×1e6）。 */
    protected fun ratioAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() / 1_000_000.0 else 0.0

    companion object {
        fun empty(): LongArray = LongArray(0)
    }
}

/** 运行状态与路由。 */
class AquaStateDiag private constructor(raw: LongArray) : DiagGroup(raw, COUNT) {
    val runtimeState: Int get() = intAt(1)
    val playbackState: Int get() = intAt(2)
    val routeMode: Int get() = intAt(3)
    val switchOutcome: Int get() = intAt(4)
    val switchError: Int get() = intAt(5)
    val switchDurationMs: Int get() = msAt(6).toInt()
    val switchSeq: Int get() = intAt(7)
    val concealment: Boolean get() = intAt(8) != 0
    val splice: Boolean get() = intAt(9) != 0
    val rateControl: Boolean get() = intAt(10) != 0

    companion object {
        const val COUNT = 11

        fun fromArray(raw: LongArray?): AquaStateDiag =
            AquaStateDiag(raw ?: DiagGroup.empty())
    }
}

/** 本地输出流（AAudio/WASAPI 回读）。 */
class AquaStreamDiag private constructor(raw: LongArray) : DiagGroup(raw, COUNT) {
    val backend: Int get() = intAt(1)
    val sampleRate: Int get() = intAt(2)
    val channels: Int get() = intAt(3)
    val performanceMode: Int get() = intAt(4)
    val framesPerBurst: Int get() = intAt(5)
    val bufferCapacityFrames: Int get() = intAt(6)
    val bufferSizeFrames: Int get() = intAt(7)
    val outputBufferingFrames: Int get() = intAt(8)
    /** 输出侧延迟（ms）。 */
    val outputBufferingMs: Double get() = msAt(9)
    val currentPaddingFrames: Int get() = intAt(10)
    val endpointLatencyMs: Double get() = msAt(11)
    val callbackCount: Long get() = longAt(12)
    val xrunCount: Long get() = longAt(13)
    val sampleRateAdjusted: Boolean get() = intAt(14) != 0
    val callbackFrames: Int get() = intAt(15)
    val callbackCostNs: Long get() = longAt(16)
    val callbackCostMaxNs: Long get() = longAt(17)
    val callbackOverruns: Long get() = longAt(18)
    val staleEventsDropped: Long get() = longAt(19)
    val emptyEventSkips: Long get() = longAt(20)
    val catchupFrames: Int get() = intAt(21)
    val catchupFramesMax: Int get() = intAt(22)
    val formatStageOverflows: Long get() = longAt(23)

    companion object {
        const val COUNT = 24

        fun fromArray(raw: LongArray?): AquaStreamDiag =
            AquaStreamDiag(raw ?: DiagGroup.empty())
    }
}

/** UDP 数据面 + heartbeat + JitterEstimator。 */
class AquaNetDiag private constructor(raw: LongArray) : DiagGroup(raw, COUNT) {
    val rxPackets: Long get() = longAt(1)
    val rxBytes: Long get() = longAt(2)
    val rxErrors: Long get() = longAt(3)
    val rxUnreachable: Long get() = longAt(4)
    val txPackets: Long get() = longAt(5)
    val txBytes: Long get() = longAt(6)
    val txErrors: Long get() = longAt(7)
    val txDropped: Long get() = longAt(8)
    val txEnqueueFailures: Long get() = longAt(9)
    val txQueueDepth: Long get() = longAt(10)
    val audioFramesAccepted: Long get() = longAt(11)
    val rxAudioGapEvents: Long get() = longAt(12)
    val rxAudioMissingFrames: Long get() = longAt(13)
    val malformedDatagrams: Long get() = longAt(14)
    val unexpectedSenderDatagrams: Long get() = longAt(15)
    val wrongSessionAcks: Long get() = longAt(16)
    val audioPayloadMismatches: Long get() = longAt(17)
    val nonAudioDatagrams: Long get() = longAt(18)
    val heartbeatAckCount: Long get() = longAt(19)
    val heartbeatAckMisses: Int get() = intAt(20)
    val heartbeatAckAgeMs: Long get() = msAt(21).toLong()
    val heartbeatFailed: Boolean get() = intAt(22) != 0
    val heartbeatHandshakeAttempts: Long get() = longAt(23)
    val estimatorJitterMs: Double get() = msAt(24)
    val estimatorBaseDelayMs: Double get() = msAt(25)
    val estimatorTransitMs: Double get() = msAt(26)
    val estimatorBaseSet: Boolean get() = intAt(27) != 0
    val estimatorPackets: Long get() = longAt(28)
    val estimatorMissingPackets: Long get() = longAt(29)
    val estimatorGapEvents: Long get() = longAt(30)
    val estimatorReorderedPackets: Long get() = longAt(31)
    val estimatorDuplicatePackets: Long get() = longAt(32)
    val estimatorLatePackets: Long get() = longAt(33)
    val rxConsecutiveErrors: Int get() = intAt(34)
    val udpFamily: Int get() = intAt(35)

    companion object {
        const val COUNT = 36

        fun fromArray(raw: LongArray?): AquaNetDiag =
            AquaNetDiag(raw ?: DiagGroup.empty())
    }
}

/** 唯一持时窗口 + 播放质量。时间量一律毫秒；`*Slots`/`dropFrames` 是计数。 */
class AquaPlayoutDiag private constructor(raw: LongArray) : DiagGroup(raw, COUNT) {
    val capacityMs: Double get() = msAt(1)
    val packetMs: Double get() = msAt(2)
    val targetMs: Double get() = msAt(3)
    val fixedTargetMs: Double get() = msAt(4)
    val initTargetMs: Double get() = msAt(5)
    val maxTargetMs: Double get() = msAt(6)
    val headroomMs: Double get() = msAt(7)
    val geometricFloorMs: Double get() = msAt(8)
    val driftFloorMs: Double get() = msAt(9)
    val leadMs: Double get() = msAt(10)
    val leadP50Ms: Double get() = msAt(11)
    val leadP99Ms: Double get() = msAt(12)
    val waterLevel: Double get() = ratioAt(13)
    val startLeadMs: Double get() = msAt(14)
    val startSkipMs: Double get() = msAt(15)
    val targetChanges: Long get() = longAt(16)
    val targetGeneration: Long get() = longAt(17)
    val adaptive: Boolean get() = intAt(18) != 0
    val anchored: Boolean get() = intAt(19) != 0
    val playSequence: Long get() = longAt(20)
    val frontier: Long get() = longAt(21)
    val mediaFrontier: Long get() = longAt(22)
    val epoch: Long get() = longAt(23)
    val pullCalls: Long get() = longAt(24)
    val pullFrames: Long get() = longAt(25)
    val pullSilenceFrames: Long get() = longAt(26)
    val missingSlots: Long get() = longAt(27)
    val late: Long get() = longAt(28)
    val outOfWindow: Long get() = longAt(29)
    val plcSlots: Long get() = longAt(30)
    val fillSlots: Long get() = longAt(31)
    val plcFailSlots: Long get() = longAt(32)
    val decodeFailSlots: Long get() = longAt(33)
    val missingRatio: Double get() = ratioAt(34)
    val fillDuty: Double get() = ratioAt(35)
    val reanchorCount: Long get() = longAt(36)
    val forwardReanchors: Long get() = longAt(37)
    val streamRestartReanchors: Long get() = longAt(38)
    val reanchorReason: Int get() = intAt(39)
    val dropEvents: Long get() = longAt(40)
    val dropFrames: Long get() = longAt(41)
    val resyncEvents: Long get() = longAt(42)
    val concealSourceSlots: Long get() = longAt(43)
    val concealLossSlots: Long get() = longAt(44)
    val stallEvents: Long get() = longAt(45)
    val stallPeakMs: Double get() = msAt(46)
    val lastStallGapMs: Double get() = msAt(47)
    val arrivalIntervalMs: Double get() = msAt(48)
    val tailP99Ms: Double get() = msAt(49)
    val tailSamples: Long get() = longAt(50)
    val leadOverDoubleTarget: Long get() = longAt(51)
    val playoutAgeMs: Double get() = msAt(52)
    val playoutAgeP99Ms: Double get() = msAt(53)
    val e2eMs: Double get() = msAt(54)
    val decodeMeanUs: Double get() = longAt(55).toDouble()
    val decodeP99Us: Double get() = longAt(56).toDouble()
    val rateRatio: Double get() = ratioAt(57)
    val blEwmaMs: Double get() = msAt(58)
    /** 源时钟漂移（ppm）；线上是毫 ppm（×1000）。 */
    val driftPpm: Double get() = longAt(59) / 1000.0
    val driftValid: Boolean get() = intAt(60) != 0
    val playoutState: Int get() = intAt(61)
    val arrivalAheadMs: Double get() = msAt(62)
    val consecutiveOow: Int get() = intAt(63)
    val lastDropReason: Int get() = intAt(64)

    companion object {
        const val COUNT = 65

        fun fromArray(raw: LongArray?): AquaPlayoutDiag =
            AquaPlayoutDiag(raw ?: DiagGroup.empty())
    }
}

/** 延迟账本：各段之和 + 未归因（ms）。 */
class AquaLedgerDiag private constructor(raw: LongArray) : DiagGroup(raw, COUNT) {
    val totalMs: Double get() = msAt(1)
    val sumMs: Double get() = msAt(2)
    val unaccountedMs: Double get() = msAt(3)
    val decodeMs: Double get() = msAt(4)
    val storeMs: Double get() = msAt(5)
    val endpointMs: Double get() = msAt(6)

    companion object {
        const val COUNT = 7

        fun fromArray(raw: LongArray?): AquaLedgerDiag =
            AquaLedgerDiag(raw ?: DiagGroup.empty())
    }
}
