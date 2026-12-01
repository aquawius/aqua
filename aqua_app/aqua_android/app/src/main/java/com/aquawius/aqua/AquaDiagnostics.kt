package com.aquawius.aqua

import androidx.compose.runtime.Immutable
import com.aquawius.aqua.native.AquaLedgerDiag
import com.aquawius.aqua.native.AquaNetDiag
import com.aquawius.aqua.native.AquaPlayoutDiag
import com.aquawius.aqua.native.AquaStateDiag
import com.aquawius.aqua.native.AquaStreamDiag
import kotlin.math.abs

/**
 * 客户端诊断快照：五个模块分组的组合视图（state / stream / net / playout / ledger）。
 *
 * 每组的解码器自带 `field_count` 校验；本类只做委托与派生展示量。
 * **时间量一律毫秒**：分组里已经是 ms（跨 JNI 时用微秒保精度），槽计数只在
 * `*Slots` 这类**计数**里出现——需要时长时用 [msOfSlots] 按会话包长换算。
 */
@Immutable
class AquaDiagnostics(
    val stateGroup: AquaStateDiag,
    val stream: AquaStreamDiag,
    val net: AquaNetDiag,
    val playout: AquaPlayoutDiag,
    val ledger: AquaLedgerDiag,
) {
    /** 五组都通过严格长度与字段数校验才可用。 */
    val isUsable: Boolean
        get() = stateGroup.isUsable && stream.isUsable && net.isUsable &&
                playout.isUsable && ledger.isUsable

    // ---- 状态 / 路由 ----
    val state: AquaRuntimeState get() = AquaRuntimeState.fromCode(stateGroup.runtimeState)
    val playbackState: AquaPlaybackState get() = AquaPlaybackState.fromCode(stateGroup.playbackState)
    val routeMode: AquaRouteMode get() = AquaRouteMode.fromCode(stateGroup.routeMode)
    val switchOutcome: AquaSwitchOutcome get() = AquaSwitchOutcome.fromCode(stateGroup.switchOutcome)
    val switchError: AquaAudioError get() = AquaAudioError.fromCode(stateGroup.switchError)
    val switchDurationMs: Int get() = stateGroup.switchDurationMs
    val switchSeq: Int get() = stateGroup.switchSeq
    val concealment: Boolean get() = stateGroup.concealment
    val splice: Boolean get() = stateGroup.splice
    val rateControl: Boolean get() = stateGroup.rateControl

    // ---- 会话 / 传输 ----
    val heartbeatFailed: Boolean get() = net.heartbeatFailed
    val heartbeatAckCount: Long get() = net.heartbeatAckCount
    val heartbeatAckMisses: Int get() = net.heartbeatAckMisses
    val heartbeatAckAgeMs: Long get() = net.heartbeatAckAgeMs
    val heartbeatHandshakeAttempts: Long get() = net.heartbeatHandshakeAttempts
    val rxPackets: Long get() = net.rxPackets
    val txPackets: Long get() = net.txPackets
    val rxBytes: Long get() = net.rxBytes
    val txBytes: Long get() = net.txBytes
    val rxErrors: Long get() = net.rxErrors
    val txErrors: Long get() = net.txErrors
    val rxUnreachable: Long get() = net.rxUnreachable
    val txDropped: Long get() = net.txDropped
    val txEnqueueFailures: Long get() = net.txEnqueueFailures
    val txQueueDepth: Long get() = net.txQueueDepth
    val audioPackets: Long get() = net.audioFramesAccepted
    val audioGapEvents: Long get() = net.rxAudioGapEvents
    val audioMissingFrames: Long get() = net.rxAudioMissingFrames
    val malformedDatagrams: Long get() = net.malformedDatagrams
    val unexpectedSenderDatagrams: Long get() = net.unexpectedSenderDatagrams
    val wrongSessionAcks: Long get() = net.wrongSessionAcks
    val audioPayloadMismatches: Long get() = net.audioPayloadMismatches
    val nonAudioDatagrams: Long get() = net.nonAudioDatagrams
    val rxConsecutiveErrors: Int get() = net.rxConsecutiveErrors
    val udpFamily: Int get() = net.udpFamily

    // ---- 网络抖动（观测层）----
    val jitterMs: Double get() = net.estimatorJitterMs
    val baseDelayMs: Double get() = net.estimatorBaseDelayMs
    val transitMs: Double get() = net.estimatorTransitMs
    val reorderedPackets: Long get() = net.estimatorReorderedPackets
    val duplicatePackets: Long get() = net.estimatorDuplicatePackets
    val latePackets: Long get() = net.estimatorLatePackets
    val estimatorPackets: Long get() = net.estimatorPackets
    val estimatorGapEvents: Long get() = net.estimatorGapEvents
    val estimatorMissingPackets: Long get() = net.estimatorMissingPackets
    val estimatorBaseSet: Boolean get() = net.estimatorBaseSet
    val tailP99Ms: Double get() = playout.tailP99Ms
    val tailSamples: Long get() = playout.tailSamples
    val arrivalIntervalMs: Double get() = playout.arrivalIntervalMs
    val stallPeakMs: Double get() = playout.stallPeakMs
    val lastStallGapMs: Double get() = playout.lastStallGapMs
    val stallEvents: Long get() = playout.stallEvents

    // ---- 缓冲 / 目标 ----
    val adaptive: Boolean get() = playout.adaptive
    val targetMs: Double get() = playout.targetMs
    val initTargetMs: Double get() = playout.initTargetMs
    val leadMs: Double get() = playout.leadMs
    val capacityMs: Double get() = playout.capacityMs
    val packetMs: Double get() = playout.packetMs
    val maxTargetMs: Double get() = playout.maxTargetMs
    val headroomMs: Double get() = playout.headroomMs
    val geometricFloorMs: Double get() = playout.geometricFloorMs
    val driftFloorMs: Double get() = playout.driftFloorMs
    val waterLevel: Double get() = playout.waterLevel
    val targetChanges: Long get() = playout.targetChanges
    val targetGeneration: Long get() = playout.targetGeneration
    val anchored: Boolean get() = playout.anchored
    val fixedTargetMs: Double get() = playout.fixedTargetMs
    val playSequence: Long get() = playout.playSequence
    val frontier: Long get() = playout.frontier
    val mediaFrontier: Long get() = playout.mediaFrontier
    val epoch: Long get() = playout.epoch
    val pullCalls: Long get() = playout.pullCalls
    val startLeadMs: Double get() = playout.startLeadMs
    val startSkipMs: Double get() = playout.startSkipMs
    val leadP50Ms: Double get() = playout.leadP50Ms
    val leadP99Ms: Double get() = playout.leadP99Ms
    val playoutAgeMs: Double get() = playout.playoutAgeMs
    val playoutAgeP99Ms: Double get() = playout.playoutAgeP99Ms
    val e2eMs: Double get() = playout.e2eMs
    val rateRatio: Double get() = playout.rateRatio
    val blEwmaMs: Double get() = playout.blEwmaMs
    val driftPpm: Double get() = playout.driftPpm
    val driftValid: Boolean get() = playout.driftValid

    /** 晶振漂移不可能超过 0.5%；超出即网络队列/阶跃污染，不能当真实漂移展示。 */
    val driftPlausible: Boolean get() = abs(driftPpm) <= 5000.0

    // ---- 播放 / 质量（计数）----
    val pullFrames: Long get() = playout.pullFrames
    val pullSilenceFrames: Long get() = playout.pullSilenceFrames
    val missingSlots: Long get() = playout.missingSlots
    val concealedSlots: Long get() = playout.plcSlots + playout.fillSlots
    val saturatedSlots: Long get() = playout.plcFailSlots
    val concealSourceSlots: Long get() = playout.concealSourceSlots
    val concealLossSlots: Long get() = playout.concealLossSlots
    val missingRatio: Double get() = playout.missingRatio
    val fillDuty: Double get() = playout.fillDuty
    val fillSlots: Long get() = playout.fillSlots
    val leadOverDoubleTarget: Long get() = playout.leadOverDoubleTarget
    val dropEvents: Long get() = playout.dropEvents
    val dropFrames: Long get() = playout.dropFrames
    val reanchorCount: Long get() = playout.reanchorCount
    val forwardReanchors: Long get() = playout.forwardReanchors
    val streamRestartReanchors: Long get() = playout.streamRestartReanchors
    val reanchorReason: Int get() = playout.reanchorReason
    val late: Long get() = playout.late
    val outOfWindow: Long get() = playout.outOfWindow
    val decodeFailSlots: Long get() = playout.decodeFailSlots
    val resyncEvents: Long get() = playout.resyncEvents
    val decodeMeanUs: Double get() = playout.decodeMeanUs
    val decodeP99Us: Double get() = playout.decodeP99Us
    val playoutState: Int get() = playout.playoutState
    val arrivalAheadMs: Double get() = playout.arrivalAheadMs
    val consecutiveOow: Int get() = playout.consecutiveOow
    val lastDropReason: Int get() = playout.lastDropReason

    // ---- 输出设备 ----
    val streamBackend: Int get() = stream.backend
    val streamPerformanceMode: Int get() = stream.performanceMode
    val streamFramesPerBurst: Int get() = stream.framesPerBurst
    val deviceBufferCapacityFrames: Int get() = stream.bufferCapacityFrames
    val deviceBufferSizeFrames: Int get() = stream.bufferSizeFrames
    val devicePaddingFrames: Int get() = stream.currentPaddingFrames
    val deviceCallbackFrames: Int get() = stream.callbackFrames
    val deviceOutputBufferingMs: Double get() = stream.outputBufferingMs
    val deviceEndpointLatencyMs: Double get() = stream.endpointLatencyMs
    val deviceCallbackCount: Long get() = stream.callbackCount
    val deviceXrunCount: Long get() = stream.xrunCount
    val deviceSampleRate: Int get() = stream.sampleRate
    val deviceChannels: Int get() = stream.channels
    val sampleRateAdjusted: Boolean get() = stream.sampleRateAdjusted
    val callbackCostNs: Long get() = stream.callbackCostNs
    val callbackCostMaxNs: Long get() = stream.callbackCostMaxNs
    val callbackOverruns: Long get() = stream.callbackOverruns
    val staleEventsDropped: Long get() = stream.staleEventsDropped
    val emptyEventSkips: Long get() = stream.emptyEventSkips
    val catchupFrames: Int get() = stream.catchupFrames
    val catchupFramesMax: Int get() = stream.catchupFramesMax
    val formatStageOverflows: Long get() = stream.formatStageOverflows

    // ---- 延迟账本 ----
    val ledgerTotalMs: Double get() = ledger.totalMs
    val ledgerSumMs: Double get() = ledger.sumMs
    val ledgerUnaccountedMs: Double get() = ledger.unaccountedMs
    val ledgerDecodeMs: Double get() = ledger.decodeMs
    val ledgerStoreMs: Double get() = ledger.storeMs
    val ledgerEndpointMs: Double get() = ledger.endpointMs

    // ---- 派生展示量 ----

    /** 槽计数 → 毫秒（会话包长；未知时 0）。 */
    fun msOfSlots(slots: Long): Double = slots * playout.packetMs

    /** 缓冲真实占用 = lead / capacity（0..1）。这是窗口用量，不是 lead/target 比值。 */
    val bufferOccupancy: Double
        get() = if (capacityMs > 0.0) (leadMs / capacityMs).coerceIn(0.0, 1.0) else 0.0

    /** lead / target：反映水位相对控制目标的倍数，可以大于 1。 */
    val leadOverTarget: Double
        get() = if (targetMs > 0.0) leadMs / targetMs else 0.0

    /** 输出静音帧占比（含预滚，与“缺帧”不是同一口径）。 */
    val silenceRatio: Double
        get() = if (pullFrames > 0) pullSilenceFrames.toDouble() / pullFrames else 0.0

    /** 本节流是否固定 target。 */
    val targetModeLabel: String
        get() = if (adaptive) {
            "自适应"
        } else if (fixedTargetMs > 0) {
            "固定 ${String.format(java.util.Locale.US, "%.0f", fixedTargetMs)} ms"
        } else {
            "固定"
        }

    /** 播放后端文案。 */
    val backendLabel: String
        get() = when (streamBackend) {
            1 -> "AAudio"
            2 -> "WASAPI"
            else -> "未运行"
        }

    /** AAudio 性能模式文案。 */
    val performanceLabel: String
        get() = when (streamPerformanceMode) {
            12 -> "低延迟"
            11 -> "省电"
            10 -> if (streamBackend == 2) "标准" else "普通"
            else -> "—"
        }

    /** 恢复动作 / 掉帧原因枚举文案。 */
    val dropReasonLabel: String
        get() = when (lastDropReason) {
            1 -> "高水位"
            2 -> "饥饿 + 越窗"
            3 -> "饥饿 + 卡死"
            4 -> "Hold 超时"
            5 -> "前向重锚"
            else -> "—"
        }

    val reanchorReasonLabel: String
        get() = when (reanchorReason) {
            1 -> "越窗突发"
            2 -> "时间戳跳变"
            3 -> "迟到突发"
            else -> "—"
        }

    /** audio::PlayoutState 的展示名（0–6）。 */
    val playoutStateLabel: String
        get() = when (playoutState) {
            0 -> "预缓冲"
            1 -> "播放中"
            2 -> "掩盖中"
            3 -> "饥饿"
            4 -> "源静默"
            5 -> "降水位"
            6 -> "重同步"
            else -> "—"
        }

    /** 本会话生效的三个播放开关（C API state 分组回读）。 */
    val playbackSwitchesLabel: String
        get() = listOf(
            "掩盖 ${if (concealment) "开" else "关"}",
            "拼接 ${if (splice) "开" else "关"}",
            "速率 ${if (rateControl) "开" else "关"}",
        ).joinToString(" / ")

    companion object {
        /** 五组任一为 null（native 失败）时返回 null——不显示半真半假的数字。 */
        fun fromGroups(
            state: AquaStateDiag?,
            stream: AquaStreamDiag?,
            net: AquaNetDiag?,
            playout: AquaPlayoutDiag?,
            ledger: AquaLedgerDiag?,
        ): AquaDiagnostics? {
            if (state == null || stream == null || net == null || playout == null ||
                ledger == null
            ) {
                return null
            }
            // 字段数不匹配时不要构造“半真半假”的快照：UI 会把缺失字段当 0，
            // 比直接显示“诊断不可用”更危险。
            if (!state.isUsable || !stream.isUsable || !net.isUsable ||
                !playout.isUsable || !ledger.isUsable
            ) {
                return null
            }
            return AquaDiagnostics(state, stream, net, playout, ledger)
        }
    }
}
