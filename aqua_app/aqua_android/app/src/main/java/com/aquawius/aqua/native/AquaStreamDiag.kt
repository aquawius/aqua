package com.aquawius.aqua.native

/**
 * 输出流几何分组（模块化诊断，契约同 [AquaLedger]）。
 *
 * 回答三个问题：输出按什么几何在跑、**谁**在做重采样、服务端通告了什么。
 * `raw[0]` 是本组字段数；时间量（端点延迟）以**微秒**上线，这里除回 1000。
 */
class AquaStreamDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    // ---- 后端与几何 ----
    val backend: Int get() = intAt(1)
    val sampleRate: Int get() = intAt(2)
    val channels: Int get() = intAt(3)
    val performanceMode: Int get() = intAt(4)
    val framesPerBurst: Int get() = intAt(5)
    val bufferCapacityFrames: Int get() = intAt(6)

    // ---- 输出侧延迟 ----
    val bufferSizeFrames: Int get() = intAt(7)
    val outputBufferingFrames: Int get() = intAt(8)
    val currentPaddingFrames: Int get() = intAt(9)
    val endpointLatencyMs: Double get() = valueAt(10) / 1000.0

    // ---- 引擎周期 ----
    val enginePeriodFrames: Int get() = intAt(11)
    val enginePeriodMinFrames: Int get() = intAt(12)
    val enginePeriodMaxFrames: Int get() = intAt(13)
    val enginePeriodDefaultFrames: Int get() = intAt(14)
    val enginePeriodFundamentalFrames: Int get() = intAt(15)

    // ---- 重采样证据 ----
    /** true = 引擎在把会话格式转成混音格式（OS SRC 在线路里，延迟不可见）。 */
    val engineResampling: Boolean get() = intAt(16) != 0
    val mixSampleRate: Int get() = intAt(17)
    val mixChannels: Int get() = intAt(18)

    // ---- 运行计数 ----
    val callbackCount: Long get() = longAt(19)
    val xrunCount: Long get() = longAt(20)

    // ---- 服务端通告 ----
    val remoteSampleRate: Int get() = intAt(21)
    val remoteChannels: Int get() = intAt(22)
    val remoteEncoding: Int get() = intAt(23)
    val remoteBitrateKbps: Int get() = intAt(24)
    val remoteFrameCount: Int get() = intAt(25)

    // ---- 端点自报时钟（WASAPI IAudioClock；AAudio = 0）----
    val clockPositionTicks: Long get() = longAt(26)
    val clockFrequencyHz: Long get() = longAt(27)

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    private fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    // 端点延迟按微秒放大后能用 Double 表示；其余整数字段直接 intAt。
    private fun valueAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() else 0.0

    companion object {
        /** 与 C 头 AQUA_STREAM_DIAG_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 28

        fun fromArray(raw: LongArray?): AquaStreamDiag =
            if (raw == null) AquaStreamDiag(LongArray(0)) else AquaStreamDiag(raw)
    }
}
