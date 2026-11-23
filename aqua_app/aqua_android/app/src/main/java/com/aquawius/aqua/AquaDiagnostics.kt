package com.aquawius.aqua

import androidx.compose.runtime.Immutable
import com.aquawius.aqua.native.AquaJbDiag
import com.aquawius.aqua.native.AquaJcDiag
import com.aquawius.aqua.native.AquaLedger
import com.aquawius.aqua.native.AquaNetDiag
import com.aquawius.aqua.native.AquaPlaybackDiag
import com.aquawius.aqua.native.AquaStateDiag
import com.aquawius.aqua.native.AquaStoreDiag
import com.aquawius.aqua.native.AquaStreamDiag

/**
 * 客户端诊断快照——**八个模块分组的组合视图**。
 *
 * 历史：这里曾经是一个按绝对下标解码的长数组，加字段会移动其后所有下标，
 * C 结构体 / JNI 写入序 / 本文件三处必须手动同步（2026-10-19 出过整块读成 0 的事故）。
 * 现在每个模块有自己的结构体、自己的 JNI 数组（首元素是本组字段数）和自己的解码器；
 * 本类只做**委托**，不再持有任何数组，也不再需要与 C 侧同步下标。
 *
 * 分组与语义（共 8 组）：
 *   stateDiag    运行状态 / 路由 / 切换事务
 *   streamDiag   输出流几何、谁在重采样、端点自报延迟与时钟
 *   netDiag      收发包、datagram 分类、heartbeat、jitter estimator
 *   jbDiag       抖动缓冲：水位 / target / 掩盖 / 欠载 / reanchor
 *   jcDiag       旧决策层：只有 adaptive / geometric floor / tail / stall / arrival 有来源，
 *                其余历史字段恒 0（UI 不展示，见 AquaJcDiag 文档）
 *   playbackDiag 播放执行：拉取 / 迟到 / 回调开销
 *   ledgerDiag   延迟账本：各段之和 + 未归因
 *   storeDiag    存店播放：重锚 / 填充 / 缺槽 / 前向跳变
 *
 * 指标语义见 aqua_core/include/aqua/diagnostics/client_diagnostics_snapshot.h。
 * `@Immutable`：八个分组对象在构造时固定，对外只读；Compose 才能跳过重组。
 */
@Immutable
class AquaDiagnostics(
    private val stateDiag: AquaStateDiag,
    private val streamDiag: AquaStreamDiag,
    private val netDiag: AquaNetDiag,
    private val jbDiag: AquaJbDiag,
    private val jcDiag: AquaJcDiag,
    private val playbackDiag: AquaPlaybackDiag,
    private val ledgerDiag: AquaLedger,
    /** 存店播放计数：爆音归因的唯一判据（重锚 / 填充 / 缺槽 / 前向跳变）。 */
    val store: AquaStoreDiag,
) {
    /** 七个历史分组都通过长度校验才算可用（新 core + 旧 UI 时可能不全）。
     *  store 组较新：构造时已要求非空，但其长度由 [AquaStoreDiag.isUsable] 单独守卫，
     *  不并入本判定以保持旧 core 的可用性语义。 */
    val isUsable: Boolean
        get() = stateDiag.isUsable && streamDiag.isUsable && netDiag.isUsable &&
            jbDiag.isUsable && jcDiag.isUsable && playbackDiag.isUsable && ledgerDiag.isUsable

    val state: AquaRuntimeState get() = AquaRuntimeState.fromCode(stateDiag.runtimeState)
    val playbackRunning: Boolean get() = stateDiag.playbackRunning
    val playbackState: AquaPlaybackState get() = AquaPlaybackState.fromCode(stateDiag.playbackState)
    val routeMode: AquaRouteMode get() = AquaRouteMode.fromCode(stateDiag.routeMode)
    val switchOutcome: AquaSwitchOutcome get() = AquaSwitchOutcome.fromCode(stateDiag.switchOutcome)
    val switchError: AquaAudioError get() = AquaAudioError.fromCode(stateDiag.switchError)
    val switchDurationMs: Int get() = stateDiag.switchDurationMs
    val rxPackets: Long get() = netDiag.rxPackets
    val rxBytes: Long get() = netDiag.rxBytes
    val rxErrors: Long get() = netDiag.rxErrors
    val rxUnreachable: Long get() = netDiag.rxUnreachable
    val txPackets: Long get() = netDiag.txPackets
    val txBytes: Long get() = netDiag.txBytes
    val txErrors: Long get() = netDiag.txErrors
    val txDropped: Long get() = netDiag.txDropped
    val txEnqueueFailures: Long get() = netDiag.txEnqueueFailures
    val txQueueDepth: Long get() = netDiag.txQueueDepth
    val heartbeatAckCount: Long get() = netDiag.heartbeatAckCount
    val heartbeatAckMisses: Int get() = netDiag.heartbeatAckMisses
    val heartbeatAckAgeMs: Long get() = netDiag.heartbeatAckAgeMs
    val heartbeatHandshakeSendAttempts: Long get() = netDiag.heartbeatHandshakeSendAttempts
    val heartbeatAckMissEvents: Long get() = netDiag.heartbeatAckMissEvents
    val audioFramesAccepted: Long get() = netDiag.audioFramesAccepted
    val rxSequenceGapEvents: Long get() = netDiag.rxAudioGapEvents
    val rxSequenceMissingFrames: Long get() = netDiag.rxAudioMissingFrames
    val malformedDatagrams: Long get() = netDiag.malformedDatagrams
    val unexpectedSenderDatagrams: Long get() = netDiag.unexpectedSenderDatagrams
    val wrongSessionAcks: Long get() = netDiag.wrongSessionAcks
    val audioPayloadMismatches: Long get() = netDiag.audioPayloadMismatches
    val nonAudioDatagrams: Long get() = netDiag.nonAudioDatagrams
    val heartbeatFailed: Boolean get() = netDiag.heartbeatFailed
    val jbWaterLevel: Double get() = jbDiag.waterLevel
    val jbUsedSlots: Int get() = jbDiag.usedSlots
    val jbCapacitySlots: Int get() = jbDiag.capacitySlots
    val jbReanchorCount: Long get() = jbDiag.reanchorCount
    val jbReanchorRequests: Long get() = jbDiag.reanchorRequests
    val jbReanchorCancels: Long get() = jbDiag.reanchorCancels
    val jbReanchorSanityRejections: Long get() = jbDiag.reanchorSanityRejections
    val jbLastReanchorSequence: Long get() = jbDiag.lastReanchorSequence
    val jbPushAccepted: Long get() = jbDiag.pushAccepted
    val jbPushRejected: Long get() = jbDiag.pushRejected
    val jbPushRejectedLate: Long get() = jbDiag.pushRejectedLate
    val jbPushRejectedSlotBusy: Long get() = jbDiag.pushRejectedSlotBusy
    val jbPushRejectedInvalid: Long get() = jbDiag.pushRejectedInvalid
    val jbPushRejectedSanity: Long get() = jbDiag.pushRejectedSanity
    val jbPullCalls: Long get() = jbDiag.pullCalls
    val jbPullFrames: Long get() = jbDiag.pullFrames
    val jbPullSilenceFrames: Long get() = jbDiag.pullSilenceFrames
    val jbFillEpisodes: Long get() = jbDiag.fillEpisodes
    val jbFillCorrectedSlots: Long get() = jbDiag.fillCorrectedSlots
    val jbDropEpisodes: Long get() = jbDiag.dropEpisodes
    val jbDropSkippedSlots: Long get() = jbDiag.dropSkippedSlots
    val jbSpliceEvents: Long get() = jbDiag.spliceEvents
    val jbLeadSlots: Int get() = jbDiag.leadSlots
    val jbPlaySequence: Long get() = jbDiag.playSequence
    val jbHighestReceivedSequence: Long get() = jbDiag.highestReceivedSequence
    /** exact media 前沿（media/F 与 jbHighestReceivedSequence 对账）。 */
    val jbMediaFrontier: Long get() = jbDiag.mediaFrontier
    val jbConsecutiveSilenceFrames: Long get() = jbDiag.consecutiveSilenceFrames
    val jbMaxSilenceRunFrames: Long get() = jbDiag.maxSilenceRunFrames
    val jbEpisodeState: Int get() = jbDiag.episodeState
    val jbReanchorPending: Boolean get() = jbDiag.reanchorPending
    val jbReanchorTargetSequence: Long get() = jbDiag.reanchorTargetSequence
    val playbackPullCalls: Long get() = playbackDiag.pullCalls
    val playbackPullFrames: Long get() = playbackDiag.pullFrames
    val playbackPullSilenceFrames: Long get() = playbackDiag.pullSilenceFrames
    val streamBackend: Int get() = streamDiag.backend
    val streamSampleRate: Long get() = streamDiag.sampleRate.toLong()
    val streamChannels: Long get() = streamDiag.channels.toLong()
    val streamPerformanceMode: Int get() = streamDiag.performanceMode
    val streamFramesPerBurst: Long get() = streamDiag.framesPerBurst.toLong()
    val streamBufferCapacityFrames: Long get() = streamDiag.bufferCapacityFrames.toLong()
    val streamCallbackCount: Long get() = streamDiag.callbackCount
    val streamCurrentPaddingFrames: Int get() = streamDiag.currentPaddingFrames
    val streamXrunCount: Long get() = streamDiag.xrunCount
    val estimatorJitterMs: Double get() = netDiag.estimatorJitterMs
    val estimatorBaseDelayMs: Double get() = netDiag.estimatorBaseDelayMs
    val estimatorTransitMs: Double get() = netDiag.estimatorTransitMs
    val estimatorReorderedPackets: Long get() = netDiag.estimatorReorderedPackets
    val estimatorDuplicatePackets: Long get() = netDiag.estimatorDuplicatePackets
    val estimatorLatePackets: Long get() = netDiag.estimatorLatePackets
    val targetSlots: Int get() = jbDiag.targetSlots
    val targetMs: Double get() = jbDiag.targetMs
    val jbUnderrunEvents: Long get() = jbDiag.underrunEvents
    val jbUnderrunFrames: Long get() = jbDiag.underrunFrames
    val jbMaxConsecutiveUnderrunSlots: Long get() = jbDiag.maxConsecutiveUnderrunSlots
    val jbConcealedSlots: Long get() = jbDiag.concealedSlots
    val jbConcealedSaturatedSlots: Long get() = jbDiag.concealedSaturatedSlots
    val jbLateUsefulPackets: Long get() = jbDiag.lateUsefulPackets
    val jbUnderrunRatio: Double get() = jbDiag.underrunRatio
    val jbFillDuty: Double get() = jbDiag.fillDuty
    val jbDropDuty: Double get() = jbDiag.dropDuty
    val jbLeadMs: Double get() = jbDiag.leadMs
    val jcAdaptive: Boolean get() = jcDiag.adaptive != 0
    // ---- 旧 jc 组：只有 adaptive / tail / stall / arrival 有来源；以下字段
    // （desired/min/max、margin/bands、underrunPenalty、dwell/fall、conceal/underrun run
    // 等）无来源恒 0。主页不再展示这些值，保留属性只为旧调用方/实验编译兼容。
    val jcDesiredSlots: Int get() = jcDiag.desiredSlots
    val jcMinSlots: Int get() = jcDiag.minSlots
    val jcMaxSlots: Int get() = jcDiag.maxSlots
    val jcMarginSource: Int get() = jcDiag.marginSource
    val jcPath: Int get() = jcDiag.path
    val jcFloorBound: Boolean get() = jcDiag.floorBound != 0
    val jcCapBound: Boolean get() = jcDiag.capBound != 0
    val jcUnderrunPenalty: Double get() = jcDiag.underrunPenalty
    val jcDwellRemainingMs: Double get() = jcDiag.dwellRemainingMs
    val jcFallRoomSlots: Double get() = jcDiag.fallRoomSlots
    val jcStallEvents: Long get() = jcDiag.stallEvents
    val jcStallPeakMs: Double get() = jcDiag.stallPeakMs
    val jcLastStallGapMs: Double get() = jcDiag.lastStallGapMs
    val jcArrivalIntervalMs: Double get() = jcDiag.arrivalIntervalMs
    val jcTailP99Ms: Double get() = jcDiag.tailP99Ms
    val jcTailSamples: Long get() = jcDiag.tailSamples
    val jcTailMarginSlots: Double get() = jcDiag.tailMarginSlots
    val jcBandWarningLow: Int get() = jcDiag.bandWarningLow
    val jcBandNormalLow: Int get() = jcDiag.bandNormalLow
    val jcBandNormalHigh: Int get() = jcDiag.bandNormalHigh
    val jcBandWarningHigh: Int get() = jcDiag.bandWarningHigh
    val jcConcealRunSlots: Int get() = jcDiag.concealRunSlots
    val jcUnderrunRunSlots: Int get() = jcDiag.underrunRunSlots
    val switchSeq: Int get() = stateDiag.switchSeq
    val enginePeriodFrames: Int get() = streamDiag.enginePeriodFrames
    val enginePeriodMinFrames: Int get() = streamDiag.enginePeriodMinFrames
    val enginePeriodMaxFrames: Int get() = streamDiag.enginePeriodMaxFrames
    val enginePeriodDefaultFrames: Int get() = streamDiag.enginePeriodDefaultFrames
    val enginePeriodFundamentalFrames: Int get() = streamDiag.enginePeriodFundamentalFrames
    val engineResampling: Boolean get() = streamDiag.engineResampling
    val mixSampleRate: Long get() = streamDiag.mixSampleRate.toLong()
    val mixChannels: Long get() = streamDiag.mixChannels.toLong()
    val bufferSizeFrames: Int get() = streamDiag.bufferSizeFrames
    val outputBufferingFrames: Int get() = streamDiag.outputBufferingFrames
    val endpointLatencyNs: Long get() = (streamDiag.endpointLatencyMs * 1_000_000.0).toLong()
    val clockPositionTicks: Long get() = streamDiag.clockPositionTicks
    val clockFrequencyHz: Long get() = streamDiag.clockFrequencyHz
    val staleEventsDropped: Long get() = playbackDiag.staleEventsDropped
    val emptyEventSkips: Long get() = playbackDiag.emptyEventSkips
    val catchupFrames: Int get() = playbackDiag.catchupFrames
    val catchupFramesMax: Int get() = playbackDiag.catchupFramesMax
    val callbackFrames: Int get() = playbackDiag.callbackFrames
    val sampleRateAdjusted: Boolean get() = playbackDiag.sampleRateAdjusted != 0
    val callbackCostNs: Long get() = playbackDiag.callbackCostNs
    val callbackCostMaxNs: Long get() = playbackDiag.callbackCostMaxNs
    val callbackOverruns: Long get() = playbackDiag.callbackOverruns
    val rxConsecutiveErrors: Int get() = netDiag.rxConsecutiveErrors
    val rxLastErrorCode: Int get() = netDiag.rxLastErrorCode
    val estimatorPackets: Long get() = netDiag.estimatorPackets
    val estimatorGapEvents: Long get() = netDiag.estimatorGapEvents
    val estimatorMissingPackets: Long get() = netDiag.estimatorMissingPackets
    val estimatorBaseSet: Boolean get() = netDiag.estimatorBaseSet
    val udpAddressFromSentinel: Boolean get() = netDiag.udpAddressFromSentinel
    val udpFamily: Int get() = netDiag.udpFamily
    val oldestReceivedSequence: Long get() = jbDiag.oldestReceivedSequence
    val concealEnabled: Boolean get() = jbDiag.concealEnabled != 0
    val concealMaxSlots: Int get() = jbDiag.concealMaxSlots
    val spliceEnabled: Boolean get() = jbDiag.spliceEnabled
    val spliceXfadeFrames: Int get() = jbDiag.spliceXfadeFrames
    val startupSlots: Int get() = jbDiag.startupSlots
    val initialTargetSlots: Int get() = jbDiag.initialTargetSlots
    val reanchorDroppedSlots: Long get() = jbDiag.reanchorDroppedSlots
    val reanchorDroppedLast: Int get() = jbDiag.reanchorDroppedLast
    val reanchorReason: Int get() = jbDiag.reanchorReason
    val effectiveMinSlots: Int get() = jcDiag.effectiveMinSlots
    val inStorm: Boolean get() = jcDiag.inStorm
    val lastStallMarginSlots: Double get() = jcDiag.lastStallMarginSlots
    val stallPeakCapSlots: Double get() = jcDiag.stallPeakCapSlots
    val fallRateSlotsPerSec: Double get() = jcDiag.fallRateSlotsPerSec
    val remoteSampleRate: Long get() = streamDiag.remoteSampleRate.toLong()
    val remoteChannels: Long get() = streamDiag.remoteChannels.toLong()
    val remoteEncoding: Int get() = streamDiag.remoteEncoding
    val remoteBitrateKbps: Long get() = streamDiag.remoteBitrateKbps.toLong()
    val remoteFrameCount: Long get() = streamDiag.remoteFrameCount.toLong()
    /** 输出静音帧占比：与「音质」卡的欠载/掩盖（没数据可用）不同口径。 */
    val silenceRatio: Double
        get() = if (jbPullFrames > 0) jbPullSilenceFrames.toDouble() / jbPullFrames else 0.0

    /** margin 胜出方（jcMarginSource 的展示名）。 */
    val marginSourceLabel: String
        get() = when (jcMarginSource) {
            1 -> "断流峰值"
            else -> "尾部分位"
        }

    /** 本拍收敛路径（jcPath 的展示名）。 */
    val pathLabel: String
        get() = when (jcPath) {
            1 -> "上调"
            2 -> "回落中"
            3 -> "锁跌保持"
            4 -> "死区滞留"
            5 -> "无时间基"
            6 -> "风暴保持"
            else -> "稳态"
        }

    /** 当前时间轴修正动作（jbEpisodeState 的展示名）：None/Filling/Dropping。 */
    val episodeStateLabel: String
        get() = when (jbEpisodeState) {
            1 -> "Fill 中"
            2 -> "Drop 中"
            else -> "稳态"
        }

    /**
     * target 当前处境的一句话结论（按诊断优先级从高到低）：
     * 顶上限 > 贴下限 > 期望与现值不等（被限速/锁跌/风暴冻结按住）> 稳态。
     */
    val targetStateLabel: String
        get() = when {
            !jcAdaptive -> "固定模式"
            jcCapBound -> "顶到上限"
            jcFloorBound -> "贴在下限"
            jcDesiredSlots > targetSlots -> "已被抬起"
            jcDesiredSlots < targetSlots -> pathLabel
            else -> "稳态"
        }
    val concealing: Boolean get() = jcConcealRunSlots > 0
    val underrunning: Boolean get() = jcUnderrunRunSlots > 0

    companion object {
        /**
         * 由八个分组构造。任一为 null（native 失败）时返回 null——
         * 与旧实现的"长度不符则整块丢弃"语义一致：宁可显示"正在收集数据"，
         * 也不显示半真半假的数字。
         */
        fun fromGroups(
            state: AquaStateDiag?,
            stream: AquaStreamDiag?,
            net: AquaNetDiag?,
            jb: AquaJbDiag?,
            jc: AquaJcDiag?,
            playback: AquaPlaybackDiag?,
            ledger: AquaLedger?,
            store: AquaStoreDiag?,
        ): AquaDiagnostics? {
            if (state == null || stream == null || net == null || jb == null ||
                jc == null || playback == null || ledger == null || store == null
            ) {
                return null
            }
            return AquaDiagnostics(state, stream, net, jb, jc, playback, ledger, store)
        }
    }
}
