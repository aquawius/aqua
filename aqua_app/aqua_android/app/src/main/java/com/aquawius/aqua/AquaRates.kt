package com.aquawius.aqua

import androidx.compose.runtime.Immutable
import com.aquawius.aqua.RateSampler.Companion.MIN_INTERVAL_MS

/**
 * 计数器每秒速率：纯 Kotlin 差分，不改 C 侧契约。
 *
 * 诊断给的是累计计数（“发送丢弃 128432”看不出此刻是否在恶化）；这里对相邻两次
 * 快照差分并除以真实 elapsed，得到 /s。采样节奏由调用方控制（App 侧 1s）。
 */
enum class AquaCounter(private val pick: (AquaDiagnostics) -> Long) {
    AudioPackets({ it.audioPackets }),
    RxPackets({ it.rxPackets }),
    TxPackets({ it.txPackets }),
    TxBytes({ it.txBytes }),
    RxBytes({ it.rxBytes }),
    AudioGaps({ it.audioGapEvents }),
    AudioMissingFrames({ it.audioMissingFrames }),
    RxUnreachable({ it.rxUnreachable }),
    TxDropped({ it.txDropped }),
    TxEnqueueFailures({ it.txEnqueueFailures }),
    HeartbeatAcks({ it.heartbeatAckCount }),
    StallEvents({ it.stallEvents }),
    Reordered({ it.reorderedPackets }),
    Duplicate({ it.duplicatePackets }),
    Late({ it.latePackets }),
    MissingSlots({ it.missingSlots }),
    Concealed({ it.concealedSlots }),
    Saturated({ it.saturatedSlots }),
    ConcealSource({ it.concealSourceSlots }),
    ConcealLoss({ it.concealLossSlots }),
    FillSlots({ it.fillSlots }),
    DropEvents({ it.dropEvents }),
    Reanchor({ it.reanchorCount }),
    ForwardReanchor({ it.forwardReanchors }),
    PullFrames({ it.pullFrames }),
    PullSilenceFrames({ it.pullSilenceFrames }),
    DeviceXrun({ it.deviceXrunCount }),
    ;

    internal fun read(d: AquaDiagnostics): Long = pick(d)
}

/** 一次采样得到的速率表：缺项 = 本拍无法计算（首拍 / 计数器回退）。 */
@Immutable
class AquaRates internal constructor(private val values: Map<AquaCounter, Double>) {
    /** 速率（单位 /s；字节类为 B/s）；null = 本拍无值。 */
    operator fun get(counter: AquaCounter): Double? = values[counter]
}

/**
 * 速率采样器：持有上一次快照作为差分基准。
 *
 * - 两次采样间隔低于 [MIN_INTERVAL_MS] 时不重算，沿用上次结果；
 * - 计数器回退（重连后从 0 重计）时本拍跳过该项；
 * - [reset] 在新连接 / STOPPED 时调用，防止跨会话差出天文数字。
 */
class RateSampler {
    private var previous: AquaDiagnostics? = null
    private var previousAtMs = 0L
    private var last: AquaRates? = null

    fun reset() {
        previous = null
        previousAtMs = 0L
        last = null
    }

    fun sample(diagnostics: AquaDiagnostics, nowMs: Long): AquaRates? {
        val baseline = previous
        val deltaMs = nowMs - previousAtMs
        if (baseline == null) {
            previous = diagnostics
            previousAtMs = nowMs
            return last
        }
        if (deltaMs < MIN_INTERVAL_MS) return last
        previous = diagnostics
        previousAtMs = nowMs
        val seconds = deltaMs / 1000.0
        val rates = HashMap<AquaCounter, Double>(AquaCounter.entries.size)
        for (counter in AquaCounter.entries) {
            val before = counter.read(baseline)
            val after = counter.read(diagnostics)
            if (after < before) continue
            rates[counter] = (after - before) / seconds
        }
        return AquaRates(rates).also { last = it }
    }

    companion object {
        /** 差分间隔下限（ms）：低于此值不重算，沿用上次速率。 */
        private const val MIN_INTERVAL_MS = 400L
    }
}
