package com.aquawius.aqua.native

/**
 * 网络数据面分组（模块化诊断，契约同 [AquaLedger]）。
 *
 * `raw[0]` = 本组字段数。estimator 的三个毫秒量以**微秒**上线，这里除回 1000；
 * `heartbeatAckAgeMs` 本身是整毫秒，原样读。
 */
class AquaNetDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    // ---- transport 计数 ----
    val rxPackets: Long get() = longAt(1)
    val rxBytes: Long get() = longAt(2)
    val rxErrors: Long get() = longAt(3)
    val rxUnreachable: Long get() = longAt(4)
    val txPackets: Long get() = longAt(5)
    val txBytes: Long get() = longAt(6)
    val txErrors: Long get() = longAt(7)
    val txDropped: Long get() = longAt(8)
    val txQueueDepth: Long get() = longAt(9)

    // ---- datagram 分类 ----
    val audioFramesAccepted: Long get() = longAt(10)
    val rxAudioGapEvents: Long get() = longAt(11)
    val rxAudioMissingFrames: Long get() = longAt(12)
    val malformedDatagrams: Long get() = longAt(13)
    val unexpectedSenderDatagrams: Long get() = longAt(14)
    val audioPayloadMismatches: Long get() = longAt(15)
    val nonAudioDatagrams: Long get() = longAt(16)

    // ---- heartbeat ----
    val heartbeatAckCount: Long get() = longAt(17)
    val heartbeatAckMisses: Int get() = intAt(18)
    val heartbeatAckAgeMs: Long get() = longAt(19)
    val heartbeatFailed: Boolean get() = intAt(20) != 0

    // ---- JitterEstimator（纯观测）----
    val estimatorJitterMs: Double get() = valueAt(21) / 1000.0
    val estimatorBaseDelayMs: Double get() = valueAt(22) / 1000.0
    val estimatorTransitMs: Double get() = valueAt(23) / 1000.0
    /** false = base_delay 尚未确立（不是"真为 0"）。 */
    val estimatorBaseSet: Boolean get() = intAt(24) != 0
    val estimatorPackets: Long get() = longAt(25)
    val estimatorMissingPackets: Long get() = longAt(26)
    val estimatorReorderedPackets: Long get() = longAt(27)
    val estimatorDuplicatePackets: Long get() = longAt(28)
    val estimatorLatePackets: Long get() = longAt(29)

    // ---- 接收路径健康 ----
    /** >0 = 接收路径正在指数退避，本身就是一个延迟贡献项。 */
    val rxConsecutiveErrors: Int get() = intAt(30)
    /** 0=未知 4=IPv4 6=IPv6。 */
    val udpFamily: Int get() = intAt(31)

    // ---- 尾部：观测层台阶 / 缺口 / 注入 / 地址自证 ----
    val estimatorTransitLevelMs: Double get() = valueAt(32) / 1000.0
    val estimatorTransitStepEvents: Long get() = longAt(33)
    val estimatorLastTransitStepMs: Double get() = valueAt(34) / 1000.0
    val estimatorGapEvents: Long get() = longAt(35)
    /** true = 服务端通告了 0.0.0.0，数据面因此复用控制面地址。 */
    val udpAddressFromSentinel: Boolean get() = intAt(36) != 0
    val injectedAudioDrops: Long get() = longAt(37)
    val wrongSessionAcks: Long get() = longAt(38)
    val heartbeatHandshakeSendAttempts: Long get() = longAt(39)
    val heartbeatAckMissEvents: Long get() = longAt(40)
    val txEnqueueFailures: Long get() = longAt(41)
    val rxLastErrorCode: Int get() = intAt(42)

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    private fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    private fun valueAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() else 0.0

    companion object {
        /** 与 C 头 AQUA_NET_DIAG_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 43

        fun fromArray(raw: LongArray?): AquaNetDiag =
            if (raw == null) AquaNetDiag(LongArray(0)) else AquaNetDiag(raw)
    }
}
