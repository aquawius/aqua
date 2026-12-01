package com.aquawius.aqua.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Code
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Insights
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.SettingsEthernet
import androidx.compose.material.icons.filled.SpeakerGroup
import androidx.compose.material.icons.filled.Storage
import androidx.compose.material.icons.filled.Timer
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedCard
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaAudioError
import com.aquawius.aqua.AquaConnectResult
import com.aquawius.aqua.AquaCounter
import com.aquawius.aqua.AquaDiagnostics
import com.aquawius.aqua.AquaRates
import com.aquawius.aqua.AquaSwitchOutcome
import com.aquawius.aqua.formatHostPort
import java.util.Locale
import kotlin.math.roundToInt

// =====================================================================
// 诊断：全部分类展示（时间一律 ms；槽计数按会话包长折算成 ms）
// =====================================================================

@Composable
internal fun MetricsSection(
    d: AquaDiagnostics?,
    rates: AquaRates?,
    format: AquaConnectResult?,
    diagnosticsError: String,
    isRunning: Boolean,
    sessionDurationMs: Long?,
    requestedDevice: String,
    streamDevice: String,
) {
    // 连接结果查询失败和“还没连上”是两件事：前者要明确报错，不能让用户
    // 一直以为还在等首拍。
    if (format == null) {
        PlaceholderCard(
            if (isRunning) "连接结果不可用（详见日志）" else "连接后此处显示实时指标",
        )
        return
    }

    MetricGroupCard("音频格式", Icons.Filled.GraphicEq, audioFormatMetrics(format))
    if (d?.isUsable != true) {
        PlaceholderCard(
            diagnosticsError.ifEmpty {
                if (isRunning) "诊断数据暂不可用（详见日志）" else "正在收集数据…"
            },
        )
        return
    }

    MetricGroupCard(
        "会话",
        Icons.Filled.Code,
        sessionMetrics(d, format, sessionDurationMs, requestedDevice, streamDevice)
    )
    MetricGroupCard("音频输出", Icons.Filled.SpeakerGroup, outputStreamMetrics(d, rates))
    MetricGroupCard("网络", Icons.Filled.SettingsEthernet, networkMetrics(d, rates))
    MetricGroupCard(
        title = "缓冲",
        icon = Icons.Filled.Storage,
        metrics = bufferMetrics(d, rates),
        progress = d.bufferOccupancy.toFloat(),
        progressLabel = "缓冲占用",
    )
    MetricGroupCard("音质与恢复", Icons.Filled.Memory, qualityMetrics(d, rates, format))
    MetricGroupCard("延迟", Icons.Filled.Timer, latencyMetrics(d))
}

@Composable
private fun PlaceholderCard(text: String) {
    OutlinedCard(Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(vertical = 32.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Icon(
                Icons.Filled.Insights,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(32.dp),
            )
            Text(
                text,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

private data class MetricEntry(
    val label: String,
    val value: String,
    val fullRow: Boolean = false,
    val rate: String? = null,
)

private fun audioFormatMetrics(f: AquaConnectResult): List<MetricEntry> = listOf(
    MetricEntry("音频编码", f.codec.label),
    MetricEntry("PCM 格式", "${f.encoding.label} / ${f.encoding.bitsPerSample} bit"),
    MetricEntry(
        "采样率",
        if (f.sampleRate % 1000 == 0) {
            "${f.sampleRate / 1000} kHz"
        } else {
            String.format(Locale.US, "%.1f kHz", f.sampleRate / 1000.0)
        },
    ),
    MetricEntry(
        "声道",
        when (f.channels) {
            1 -> "单声道"
            2 -> "立体声"
            else -> "${f.channels} 声道"
        },
    ),
    MetricEntry("码率", if (f.bitrateKbps > 0) "${f.bitrateKbps} kbps" else "—"),
    MetricEntry(
        "打包时长",
        // F 是 core 内部的切片单位，桌面只暴露毫秒（桌面端与 CLI 同一口径）。
        if (f.packetMs > 0) "${f.packetMs.formatOneDecimal()} ms" else "—",
    ),
    // 与桌面端同一十六进制写法（0x + 大写）。
    MetricEntry(
        "流 / SSRC",
        String.format(Locale.US, "0x%08X / 0x%08X", f.streamId, f.ssrc),
        fullRow = true,
    ),
)

private fun sessionMetrics(
    d: AquaDiagnostics,
    f: AquaConnectResult,
    durationMs: Long?,
    requestedDevice: String,
    streamDevice: String,
): List<MetricEntry> {
    val switch = when (d.switchOutcome) {
        AquaSwitchOutcome.NONE -> "—"
        else -> buildString {
            append(d.switchOutcome.label)
            if (d.switchError != AquaAudioError.NONE) append(" / ").append(d.switchError.label)
        }
    }
    return listOf(
        MetricEntry("运行状态", d.state.label),
        MetricEntry("播放状态", d.playbackState.label),
        MetricEntry("会话 ID", String.format(Locale.US, "0x%08X", f.sessionId)),
        MetricEntry("时长", durationMs?.let { formatDuration(it) } ?: "—"),
        MetricEntry("播放路由", d.routeMode.label),
        MetricEntry("最近切换", switch, fullRow = true),
        MetricEntry(
            "切换耗时",
            if (d.switchOutcome == AquaSwitchOutcome.NONE) "—" else "${d.switchDurationMs} ms",
        ),
        MetricEntry("切换序号", d.switchSeq.f0()),
        MetricEntry("请求设备", requestedDevice, fullRow = true),
        MetricEntry("输出设备", streamDevice, fullRow = true),
        MetricEntry("播放开关", d.playbackSwitchesLabel, fullRow = true),
        MetricEntry(
            "服务端通告",
            formatHostPort(f.advertisedUdpAddress, f.advertisedUdpPort),
            fullRow = true,
        ),
        MetricEntry(
            "实际对端",
            formatHostPort(f.activeUdpAddress, f.activeUdpPort),
            fullRow = true,
        ),
    )
}

private fun outputStreamMetrics(d: AquaDiagnostics, r: AquaRates?): List<MetricEntry> {
    val metrics = mutableListOf(
        MetricEntry("后端", d.backendLabel),
        MetricEntry("性能模式", d.performanceLabel),
        MetricEntry(
            "输出格式",
            if (d.deviceSampleRate > 0) {
                "${d.deviceSampleRate} Hz / ${d.deviceChannels} 声道"
            } else {
                "—"
            },
        ),
        MetricEntry(
            "回调粒度",
            when {
                d.deviceCallbackFrames > 0 -> "${d.deviceCallbackFrames} 帧"
                d.streamFramesPerBurst > 0 -> "${d.streamFramesPerBurst} 帧"
                else -> "—"
            },
        ),
        MetricEntry(
            "设备缓冲（容量/实际）",
            when {
                d.deviceBufferCapacityFrames > 0 && d.deviceBufferSizeFrames > 0 ->
                    "${d.deviceBufferCapacityFrames} / ${d.deviceBufferSizeFrames} 帧"

                d.deviceBufferSizeFrames > 0 -> "${d.deviceBufferSizeFrames} 帧"
                else -> "—"
            },
            fullRow = true,
        ),
        MetricEntry(
            "输出积压",
            if (d.deviceOutputBufferingMs > 0.0) "${d.deviceOutputBufferingMs.f2()} ms" else "—",
        ),
        MetricEntry(
            "端点延迟",
            if (d.streamBackend == 2 && d.deviceEndpointLatencyMs > 0.0) {
                "${d.deviceEndpointLatencyMs.f2()} ms"
            } else {
                "—"
            },
        ),
        MetricEntry(
            "设备欠载",
            if (d.streamBackend == 1) d.deviceXrunCount.f0() else "—",
            rate = if (d.streamBackend == 1) r.count(AquaCounter.DeviceXrun) else null,
        ),
        MetricEntry("回调次数", d.deviceCallbackCount.f0()),
        MetricEntry(
            "回调耗时/峰值",
            if (d.deviceCallbackCount > 0) {
                "${d.callbackCostNs.nsToMs()} / ${d.callbackCostMaxNs.nsToMs()}"
            } else {
                "—"
            },
            fullRow = true,
        ),
        MetricEntry("回调超时", d.callbackOverruns.f0()),
        MetricEntry("格式转换溢出", d.formatStageOverflows.f0()),
        MetricEntry("过期事件", d.staleEventsDropped.f0()),
    )
    if (d.streamBackend == 1) {
        metrics += MetricEntry("系统重采样", if (d.sampleRateAdjusted) "是" else "否")
    }
    if (d.streamBackend == 2) {
        metrics += MetricEntry("端点填充", "${d.devicePaddingFrames} 帧")
        metrics += MetricEntry("空事件跳过", d.emptyEventSkips.f0())
        metrics += MetricEntry("补帧量", "${d.catchupFrames} / 峰值 ${d.catchupFramesMax} 帧")
    }
    return metrics
}

private fun networkMetrics(
    d: AquaDiagnostics,
    r: AquaRates?,
): List<MetricEntry> = listOf(
    MetricEntry(
        "心跳",
        when {
            d.heartbeatFailed -> "中断"
            d.heartbeatAckAgeMs < 0 -> "等待"
            d.heartbeatAckMisses > 0 -> "波动"
            else -> "正常"
        },
    ),
    MetricEntry("ACK 总数", d.heartbeatAckCount.f0(), rate = r.count(AquaCounter.HeartbeatAcks)),
    MetricEntry("连续未 ACK", d.heartbeatAckMisses.f0()),
    MetricEntry(
        "距上次 ACK",
        if (d.heartbeatAckAgeMs < 0) {
            "—"
        } else {
            "${d.heartbeatAckAgeMs} ms"
        },
    ),
    MetricEntry("握手发送", d.heartbeatHandshakeAttempts.f0()),
    MetricEntry("音频帧", d.audioPackets.f0(), rate = r.count(AquaCounter.AudioFrames)),
    MetricEntry("收包", d.rxPackets.f0(), rate = r.count(AquaCounter.RxPackets)),
    MetricEntry("发包", d.txPackets.f0(), rate = r.count(AquaCounter.TxPackets)),
    MetricEntry("下行流量", d.rxBytes.fBytes(), rate = r.bytes(AquaCounter.RxBytes)),
    MetricEntry("上行流量", d.txBytes.fBytes(), rate = r.bytes(AquaCounter.TxBytes)),
    MetricEntry("接收错误", d.rxErrors.f0()),
    MetricEntry("发送错误", d.txErrors.f0()),
    MetricEntry("不可达", d.rxUnreachable.f0(), rate = r.count(AquaCounter.RxUnreachable)),
    MetricEntry("发送丢弃", d.txDropped.f0(), rate = r.count(AquaCounter.TxDropped)),
    MetricEntry(
        "入队失败",
        d.txEnqueueFailures.f0(),
        rate = r.count(AquaCounter.TxEnqueueFailures)
    ),
    MetricEntry("发送队列", d.txQueueDepth.f0()),
    MetricEntry("接收缺口", d.audioGapEvents.f0(), rate = r.count(AquaCounter.AudioGaps)),
    MetricEntry(
        "缺口缺失帧",
        d.audioMissingFrames.f0(),
        rate = r.count(AquaCounter.AudioMissingFrames)
    ),
    MetricEntry("格式错误包", d.malformedDatagrams.f0()),
    MetricEntry("来源异常包", d.unexpectedSenderDatagrams.f0()),
    MetricEntry("会话不符包", d.wrongSessionAcks.f0()),
    MetricEntry("负载不符包", d.audioPayloadMismatches.f0()),
    MetricEntry("非音频包", d.nonAudioDatagrams.f0()),
    MetricEntry("抖动均值", "${d.jitterMs.f2()} ms"),
    MetricEntry("路径底噪", "${d.baseDelayMs.formatOneDecimal()} ms"),
    MetricEntry("相对时延", "${d.transitMs.formatOneDecimal()} ms"),
    MetricEntry("底噪状态", if (d.estimatorBaseSet) "已建立" else "未建立"),
    MetricEntry("观测包数", d.estimatorPackets.f0()),
    MetricEntry("统计缺口", d.estimatorGapEvents.f0()),
    MetricEntry("估计缺失", d.estimatorMissingPackets.f0()),
    MetricEntry(
        "乱序 / 重复 / 迟到",
        "${d.reorderedPackets.f0()} / ${d.duplicatePackets.f0()} / ${d.latePackets.f0()}",
        fullRow = true,
        rate = r.counts(AquaCounter.Reordered, AquaCounter.Duplicate, AquaCounter.Late),
    ),
    MetricEntry(
        "尾部 P99",
        if (d.tailP99Ms < 0) "窗口未满" else "${d.tailP99Ms.formatOneDecimal()} ms",
    ),
    MetricEntry("尾部样本", d.tailSamples.f0()),
    MetricEntry("到达间隔", "${d.arrivalIntervalMs.f2()} ms"),
    MetricEntry("断流峰值", "${d.stallPeakMs.formatOneDecimal()} ms"),
    MetricEntry("最近断流", "${d.lastStallGapMs.formatOneDecimal()} ms"),
    MetricEntry("断流次数", d.stallEvents.f0(), rate = r.count(AquaCounter.StallEvents)),
    MetricEntry("接收连续错误", d.rxConsecutiveErrors.f0()),
    MetricEntry(
        "UDP 地址族",
        when (d.udpFamily) {
            4 -> "IPv4"
            6 -> "IPv6"
            else -> "未知"
        },
    ),
)

private fun bufferMetrics(d: AquaDiagnostics, r: AquaRates?): List<MetricEntry> = listOf(
    MetricEntry("缓冲占用", "${(d.bufferOccupancy * 100).formatOneDecimal()}%"),
    MetricEntry("容量", "${d.capacityMs.f0()} ms"),
    MetricEntry("包长", "${d.packetMs.f2()} ms"),
    MetricEntry("target", "${d.targetMs.formatOneDecimal()} ms"),
    MetricEntry("lead", "${d.leadMs.formatOneDecimal()} ms"),
    MetricEntry("lead / target", String.format(Locale.US, "%.2f×", d.leadOverTarget)),
    MetricEntry("T_max", "${d.maxTargetMs.formatOneDecimal()} ms"),
    MetricEntry("T_max 余量", "${d.headroomMs.formatOneDecimal()} ms"),
    MetricEntry("几何地板", "${d.geometricFloorMs.formatOneDecimal()} ms"),
    MetricEntry("漂移地板", "${d.driftFloorMs.formatOneDecimal()} ms"),
    MetricEntry("初始 target", "${d.initTargetMs.formatOneDecimal()} ms"),
    MetricEntry("target 模式", d.targetModeLabel),
    MetricEntry("target 变化", d.targetChanges.f0()),
    MetricEntry("target 代次", d.targetGeneration.f0()),
    MetricEntry("已锚定", if (d.anchored) "是" else "否"),
    MetricEntry("起始深度", "${d.startLeadMs.formatOneDecimal()} ms"),
    MetricEntry("开播跳过", "${d.startSkipMs.formatOneDecimal()} ms"),
    MetricEntry(
        "lead p50 / p99",
        "${d.leadP50Ms.formatOneDecimal()} / ${d.leadP99Ms.formatOneDecimal()} ms"
    ),
    MetricEntry("播放速率比", String.format(Locale.US, "%.5f", d.rateRatio)),
    MetricEntry("水位 EWMA", "${d.blEwmaMs.formatOneDecimal()} ms"),
    MetricEntry(
        "源时钟漂移",
        when {
            !d.driftValid -> "未收敛"
            !d.driftPlausible -> "受网络抖动污染"
            else -> String.format(Locale.US, "%.1f ppm", d.driftPpm)
        },
    ),
    MetricEntry(
        "播放头 / 前沿",
        "${d.playSequence} / ${d.frontier}",
        fullRow = true,
    ),
    MetricEntry("媒体前沿", d.mediaFrontier.f0()),
    MetricEntry("重锚纪元", d.epoch.f0()),
)

private fun qualityMetrics(
    d: AquaDiagnostics,
    r: AquaRates?,
    format: AquaConnectResult,
): List<MetricEntry> {
    val packetMs = d.packetMs
    val sampleRate = format.sampleRate.takeIf { it > 0 } ?: 48000
    return listOf(
        MetricEntry("输出帧", d.pullFrames.f0(), rate = r.count(AquaCounter.PullFrames)),
        MetricEntry(
            "静音帧（含预滚）",
            d.pullSilenceFrames.f0(),
            rate = r.count(AquaCounter.PullSilenceFrames),
        ),
        MetricEntry("静音占比", "${(d.silenceRatio * 100).f3()}%"),
        MetricEntry("拉取调用", d.pullCalls.f0()),
        MetricEntry(
            "缺帧",
            "${(d.missingSlots * packetMs).formatOneDecimal()} ms",
            rate = r.ms(AquaCounter.MissingSlots, packetMs)
        ),
        MetricEntry(
            "掩盖",
            "${(d.concealedSlots * packetMs).formatOneDecimal()} ms",
            rate = r.ms(AquaCounter.Concealed, packetMs)
        ),
        MetricEntry(
            "掩盖转静音",
            "${(d.saturatedSlots * packetMs).formatOneDecimal()} ms",
            rate = r.ms(AquaCounter.Saturated, packetMs),
        ),
        MetricEntry("源断档", "${(d.concealSourceSlots * packetMs).formatOneDecimal()} ms"),
        MetricEntry("网络丢包", "${(d.concealLossSlots * packetMs).formatOneDecimal()} ms"),
        MetricEntry("缺帧率", "${(d.missingRatio * 100).f3()}%"),
        MetricEntry("Fill 占空比", "${(d.fillDuty * 100).f2()}%"),
        MetricEntry("Fill 时长", "${(d.fillSlots * packetMs).formatOneDecimal()} ms"),
        MetricEntry("lead 超 2×target", d.leadOverDoubleTarget.f0()),
        MetricEntry("降水位次数", d.dropEvents.f0(), rate = r.count(AquaCounter.DropEvents)),
        MetricEntry("降水位跳过", "${(d.dropFrames * 1000.0 / sampleRate).formatOneDecimal()} ms"),
        MetricEntry("重锚次数", d.reanchorCount.f0(), rate = r.count(AquaCounter.Reanchor)),
        MetricEntry(
            "前向重锚",
            d.forwardReanchors.f0(),
            rate = r.count(AquaCounter.ForwardReanchor)
        ),
        MetricEntry("重启重锚", d.streamRestartReanchors.f0()),
        MetricEntry("最近重锚原因", d.reanchorReasonLabel, fullRow = true),
        MetricEntry("迟到", d.late.f0()),
        MetricEntry("越窗", d.outOfWindow.f0()),
        MetricEntry("解码失败", "${(d.decodeFailSlots * packetMs).formatOneDecimal()} ms"),
        MetricEntry(
            "解码耗时 均值 / P99",
            if (d.decodeMeanUs > 0.0 || d.decodeP99Us > 0.0) {
                "${d.decodeMeanUs.f0()} / ${d.decodeP99Us.f0()} µs"
            } else {
                "—"
            },
            fullRow = true,
        ),
        MetricEntry("重同步", d.resyncEvents.f0()),
        MetricEntry("播放状态机", d.playoutStateLabel),
        MetricEntry("到达领先", "${d.arrivalAheadMs.formatOneDecimal()} ms"),
        MetricEntry("连续越窗", d.consecutiveOow.f0()),
        MetricEntry("最近降水位原因", d.dropReasonLabel, fullRow = true),
    )
}

private fun latencyMetrics(d: AquaDiagnostics): List<MetricEntry> = listOf(
    MetricEntry("总延迟", "${d.ledgerTotalMs.f2()} ms"),
    MetricEntry("分段之和", "${d.ledgerSumMs.f2()} ms"),
    MetricEntry("未归因", "${d.ledgerUnaccountedMs.f2()} ms"),
    MetricEntry("解码", "${d.ledgerDecodeMs.f2()} ms"),
    MetricEntry("存储等待", "${d.ledgerStoreMs.f2()} ms"),
    MetricEntry("端点", "${d.ledgerEndpointMs.f2()} ms"),
    MetricEntry(
        "播放年龄 p50 / p99",
        "${d.playoutAgeMs.formatOneDecimal()} / ${d.playoutAgeP99Ms.formatOneDecimal()} ms",
        fullRow = true
    ),
    MetricEntry("端到端", "${d.e2eMs.formatOneDecimal()} ms"),
)

@Composable
private fun MetricGroupCard(
    title: String,
    icon: ImageVector,
    metrics: List<MetricEntry>,
    progress: Float? = null,
    progressLabel: String = "占用",
) {
    OutlinedCard(Modifier.fillMaxWidth()) {
        Column(
            Modifier.padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Row(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(
                    icon,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                )
                Text(
                    title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Medium,
                )
                Spacer(Modifier.weight(1f))
                if (progress != null) {
                    Text(
                        "$progressLabel ${(progress * 100).roundToInt()}%",
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            var index = 0
            while (index < metrics.size) {
                val entry = metrics[index]
                if (entry.fullRow) {
                    MetricCell(entry)
                    index++
                } else {
                    val next = metrics.getOrNull(index + 1)
                    if (next != null && !next.fullRow) {
                        Row(
                            Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            MetricCell(entry, Modifier.weight(1f))
                            MetricCell(next, Modifier.weight(1f))
                        }
                        index += 2
                    } else {
                        Row(
                            Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            MetricCell(entry, Modifier.weight(1f))
                            Spacer(Modifier.weight(1f))
                        }
                        index++
                    }
                }
            }
            if (progress != null) {
                LinearProgressIndicator(
                    progress = { progress.coerceIn(0f, 1f) },
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        }
    }
}

@Composable
private fun MetricCell(entry: MetricEntry, modifier: Modifier = Modifier) {
    Column(modifier) {
        Text(
            entry.label,
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            entry.value.ifEmpty { "—" },
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.Medium,
        )
        if (entry.rate != null) {
            Text(
                entry.rate,
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}
