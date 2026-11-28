package com.aquawius.aqua.ui

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Autorenew
import androidx.compose.material.icons.filled.BluetoothAudio
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Code
import androidx.compose.material.icons.filled.Error
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Headphones
import androidx.compose.material.icons.filled.Headset
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.Insights
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.NetworkCheck
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.SettingsEthernet
import androidx.compose.material.icons.filled.Speaker
import androidx.compose.material.icons.filled.SpeakerGroup
import androidx.compose.material.icons.filled.Stop
import androidx.compose.material.icons.filled.Storage
import androidx.compose.material.icons.filled.SwapHoriz
import androidx.compose.material.icons.filled.Timer
import androidx.compose.material.icons.filled.Usb
import androidx.compose.material3.Button
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExposedDropdownMenuAnchorType
import androidx.compose.material3.ExposedDropdownMenuBox
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.OutlinedCard
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaAudioError
import com.aquawius.aqua.AquaConnectResult
import com.aquawius.aqua.AquaController
import com.aquawius.aqua.AquaCounter
import com.aquawius.aqua.AquaDiagnostics
import com.aquawius.aqua.AquaRates
import com.aquawius.aqua.AquaRouteMode
import com.aquawius.aqua.AquaRuntimeState
import com.aquawius.aqua.AquaSwitchOutcome
import com.aquawius.aqua.AudioDeviceMonitor
import com.aquawius.aqua.CodecPreference
import com.aquawius.aqua.PacketPreference
import com.aquawius.aqua.StreamSettings
import com.aquawius.aqua.formatHostPort
import com.aquawius.aqua.ui.theme.AquaTheme
import java.util.Locale
import kotlin.math.roundToInt

/** 首页：连接 + 流协商（codec/ptime/Opus）+ 分门别类的全部诊断（毫秒口径）。 */
@Composable
fun AquaScreen(controller: AquaController, modifier: Modifier = Modifier) {
    var showDevicePicker by remember { mutableStateOf(false) }
    Column(
        modifier = modifier
            .fillMaxSize()
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Column(
            modifier = Modifier
                .weight(1f)
                .verticalScroll(rememberScrollState()),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            val inputsLocked = controller.isRunning || controller.connecting || controller.stopping
            ConnectionForm(controller, enabled = !inputsLocked)
            HorizontalDivider(Modifier.padding(vertical = 4.dp))

            MetricsSection(
                d = controller.diagnostics,
                rates = controller.rates,
                format = controller.connectResult,
                diagnosticsError = controller.diagnosticsError,
                isRunning = controller.isRunning,
                sessionDurationMs = controller.sessionDurationMs,
                requestedDevice = controller.requestedPlaybackDeviceId
                    .takeIf { it.isNotEmpty() }
                    ?.let { deviceDisplayName(controller, it) }
                    ?: "跟随系统",
                streamDevice = controller.streamPlaybackDeviceId
                    .takeIf { it.isNotEmpty() }
                    ?.let { deviceDisplayName(controller, it) }
                    ?: "—",
            )
        }

        // 底部固定区：切换降级横幅 → 状态横幅 → 连接按钮 + 设备按钮。
        var lastSwitchNotice by remember { mutableStateOf("") }
        controller.switchNotice?.let { lastSwitchNotice = it }
        AnimatedVisibility(
            visible = controller.switchNotice != null,
            enter = slideInVertically(tween(220)) { it / 2 } + fadeIn(tween(220)),
            exit = slideOutVertically(tween(200)) { it / 2 } + fadeOut(tween(160)),
        ) {
            SwitchNoticeBanner(lastSwitchNotice)
        }
        StatusBanner(controller)
        Row(
            horizontalArrangement = Arrangement.spacedBy(12.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            ConnectButton(controller, Modifier.weight(1f))
            FilledTonalIconButton(
                onClick = { showDevicePicker = true },
                enabled = !controller.connecting && !controller.stopping,
                modifier = Modifier.size(52.dp),
            ) {
                Icon(Icons.Filled.Headphones, contentDescription = "播放设备")
            }
        }
    }

    if (showDevicePicker) {
        PlaybackDevicePicker(controller, onDismiss = { showDevicePicker = false })
    }
}

/**
 * 连接表单：地址/端口是输入框；编码、打包时长、Opus 码率是与设置页一致的
 * 无边框选择行（标题 + 说明 + 右侧当前值，无下三角）。连接后整体锁定。
 */
@Composable
private fun ConnectionForm(controller: AquaController, enabled: Boolean) {
    OutlinedCard(Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            OutlinedTextField(
                value = controller.serverIp,
                onValueChange = { controller.serverIp = it },
                label = { Text("服务器地址") },
                singleLine = true,
                enabled = enabled,
                modifier = Modifier.fillMaxWidth(),
            )
            OutlinedTextField(
                value = controller.serverPort,
                onValueChange = { controller.serverPort = it.filter(Char::isDigit).take(5) },
                label = { Text("控制端口") },
                singleLine = true,
                enabled = enabled,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                modifier = Modifier.fillMaxWidth(),
            )
            HorizontalDivider()
            ChoiceRow(
                title = "音频编码",
                subtitle = when (controller.stream.codec) {
                    CodecPreference.AUTO -> "自动表示使用服务端下发的默认值"
                    CodecPreference.PCM -> "原始音频流，需要更高带宽；内网环境推荐"
                    CodecPreference.OPUS -> "压缩音频流，更省带宽；非内网环境推荐"
                },
                value = controller.stream.codec.label,
                options = CodecPreference.entries.map { it.label to it },
                enabled = enabled,
                onSelect = { codec ->
                    controller.updateStream {
                        it.copy(
                            codec = codec,
                            // 2 ms 只在显式 PCM 下安全；切到其它 codec 时退回自动。
                            packet = if (codec != CodecPreference.PCM &&
                                it.packet == PacketPreference.MS_2
                            ) {
                                PacketPreference.AUTO
                            } else {
                                it.packet
                            },
                        )
                    }
                },
            )
            HorizontalDivider()
            ChoiceRow(
                title = "打包时长",
                subtitle = "自动表示使用服务端下发的默认值",
                value = controller.stream.packet.label,
                options = PacketPreference.optionsFor(controller.stream.codec)
                    .map { it.label to it },
                enabled = enabled,
                onSelect = { packet -> controller.updateStream { it.copy(packet = packet) } },
            )
            HorizontalDivider()
            ChoiceRow(
                title = "Opus 码率",
                subtitle = "仅在 Opus 编码下生效",
                value = if (controller.stream.codec == CodecPreference.PCM) {
                    "—"
                } else {
                    StreamSettings.opusBitrateLabel(controller.stream.opusKbps)
                },
                options = StreamSettings.OPUS_BITRATES.map {
                    StreamSettings.opusBitrateLabel(it) to it
                },
                enabled = enabled && controller.stream.codec != CodecPreference.PCM,
                onSelect = { kbps -> controller.updateStream { it.copy(opusKbps = kbps) } },
            )
        }
    }
}

/**
 * 设置页样式：标题 + 说明在左，当前值在右；只有当前值是可点击锚点，
 * 因此不会出现整行水波纹。菜单用 DropdownMenu，宽度随选项内容。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun <T> ChoiceRow(
    title: String,
    subtitle: String,
    value: String,
    options: List<Pair<String, T>>,
    enabled: Boolean,
    onSelect: (T) -> Unit,
) {
    var expanded by remember { mutableStateOf(false) }
    // 连接开始时整组选项会禁用；若菜单正好开着，立即收回，避免继续改配置。
    LaunchedEffect(enabled) {
        if (!enabled) expanded = false
    }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .alpha(if (enabled) 1f else 0.45f),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f).padding(end = 16.dp)) {
            Text(title, style = MaterialTheme.typography.bodyLarge)
            Text(
                subtitle,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        ExposedDropdownMenuBox(
            expanded = expanded,
            onExpandedChange = { if (enabled) expanded = it },
        ) {
            Text(
                value,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.primary,
                modifier = Modifier.menuAnchor(ExposedDropdownMenuAnchorType.PrimaryNotEditable),
            )
            DropdownMenu(
                expanded = expanded,
                onDismissRequest = { expanded = false },
            ) {
                options.forEach { (optionLabel, option) ->
                    DropdownMenuItem(
                        text = { Text(optionLabel) },
                        onClick = {
                            expanded = false
                            onSelect(option)
                        },
                        trailingIcon = if (optionLabel == value) {
                            { Icon(Icons.Filled.Check, contentDescription = null) }
                        } else {
                            null
                        },
                    )
                }
            }
        }
    }
}

private data class StatusStyle(
    val container: Color,
    val onContainer: Color,
    val icon: ImageVector,
)

/** 状态横幅语义链：停止中 → 播放中 → 连接中 → 将重连 → 连接失败 → 其它。 */
@Composable
private fun StatusBanner(controller: AquaController) {
    val scheme = MaterialTheme.colorScheme
    val state = controller.state
    val style = when {
        controller.stopping -> StatusStyle(
            scheme.secondaryContainer, scheme.onSecondaryContainer, Icons.Filled.Autorenew,
        )

        state == AquaRuntimeState.RUNNING || state == AquaRuntimeState.DEGRADED -> StatusStyle(
            scheme.primaryContainer, scheme.onPrimaryContainer, Icons.Filled.CheckCircle,
        )

        controller.connecting -> StatusStyle(
            scheme.tertiaryContainer, scheme.onTertiaryContainer, Icons.Filled.Autorenew,
        )

        state == AquaRuntimeState.STOPPED && controller.willAutoReconnect -> StatusStyle(
            scheme.secondaryContainer, scheme.onSecondaryContainer, Icons.Filled.Autorenew,
        )

        controller.connectionFailed -> StatusStyle(
            scheme.errorContainer, scheme.onErrorContainer, Icons.Filled.Error,
        )

        else -> StatusStyle(
            scheme.secondaryContainer, scheme.onSecondaryContainer, Icons.Filled.Info,
        )
    }
    val label = when {
        controller.stopping -> "断开中"
        controller.connecting && controller.reconnecting -> "自动重连中"
        controller.connecting -> "连接中"
        state == AquaRuntimeState.RUNNING || state == AquaRuntimeState.DEGRADED -> state.label
        state == AquaRuntimeState.STOPPED && controller.willAutoReconnect -> "已停止 · 将自动重连"
        controller.connectionFailed -> "连接失败"
        else -> state.label
    }
    Surface(
        color = style.container,
        contentColor = style.onContainer,
        shape = MaterialTheme.shapes.large,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 16.dp, vertical = 12.dp),
            horizontalArrangement = Arrangement.spacedBy(12.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(style.icon, contentDescription = null)
            Column(
                Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    "连接状态：$label",
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                if (controller.lastError.isNotEmpty()) {
                    Text(
                        controller.lastError,
                        style = MaterialTheme.typography.bodySmall,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }
    }
}

@Composable
private fun ConnectButton(controller: AquaController, modifier: Modifier = Modifier) {
    val cancelReconnect = !controller.isRunning &&
        controller.state == AquaRuntimeState.STOPPED && controller.willAutoReconnect
    if (controller.isRunning || cancelReconnect) {
        FilledTonalButton(
            onClick = { controller.disconnect() },
            enabled = !controller.stopping,
            modifier = modifier.height(52.dp),
        ) {
            Icon(Icons.Filled.Stop, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text(if (cancelReconnect) "取消重连" else "断开连接")
        }
    } else {
        Button(
            onClick = { controller.connect() },
            enabled = !controller.connecting && !controller.stopping,
            modifier = modifier.height(52.dp),
        ) {
            Icon(Icons.Filled.PlayArrow, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text("连接")
        }
    }
}

@Composable
private fun SwitchNoticeBanner(text: String) {
    Surface(
        color = MaterialTheme.colorScheme.tertiaryContainer,
        contentColor = MaterialTheme.colorScheme.onTertiaryContainer,
        shape = MaterialTheme.shapes.large,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 16.dp, vertical = 12.dp),
            horizontalArrangement = Arrangement.spacedBy(12.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(Icons.Filled.SwapHoriz, contentDescription = null)
            Text(text, style = MaterialTheme.typography.bodyMedium)
        }
    }
}

/** 播放设备选择弹层：跟随系统 + 各输出设备。 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun PlaybackDevicePicker(controller: AquaController, onDismiss: () -> Unit) {
    val routeMode = controller.diagnostics?.routeMode
    val requestedId = controller.requestedPlaybackDeviceId
    val streamName = controller.streamPlaybackDeviceId.takeIf { it.isNotEmpty() }
        ?.let { deviceDisplayName(controller, it) }
    val pickingInitial = !controller.isRunning
    val pendingId = controller.pendingPlaybackDeviceId

    ModalBottomSheet(onDismissRequest = onDismiss) {
        Column(
            Modifier
                .fillMaxWidth()
                .verticalScroll(rememberScrollState())
                .padding(bottom = 24.dp),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 16.dp, vertical = 12.dp),
                horizontalArrangement = Arrangement.spacedBy(16.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(
                    Icons.Filled.Headphones,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                )
                Column {
                    Text(
                        "播放设备",
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        if (pickingInitial) {
                            if (pendingId == AquaController.FOLLOW_SYSTEM_DEVICE_ID) "起步：跟随系统"
                            else "起步：${deviceDisplayName(controller, "android:$pendingId")}"
                        } else if (streamName != null) {
                            "当前输出：$streamName"
                        } else {
                            routeMode?.label ?: "跟随系统"
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            HorizontalDivider()
            ListItem(
                headlineContent = { Text("跟随系统") },
                supportingContent = {
                    Text("由系统决定输出设备，不锁定具体设备")
                },
                leadingContent = { Icon(Icons.Filled.Autorenew, contentDescription = null) },
                trailingContent = {
                    val selected = if (pickingInitial) {
                        pendingId == AquaController.FOLLOW_SYSTEM_DEVICE_ID
                    } else {
                        requestedId.isEmpty()
                    }
                    if (selected) {
                        Icon(
                            Icons.Filled.Check,
                            contentDescription = "已选择",
                            tint = MaterialTheme.colorScheme.primary,
                        )
                    }
                },
                modifier = Modifier.clickable {
                    if (pickingInitial) {
                        controller.pendingPlaybackDeviceId = AquaController.FOLLOW_SYSTEM_DEVICE_ID
                    } else {
                        controller.setPlaybackDevice(AquaController.FOLLOW_SYSTEM_DEVICE_ID)
                    }
                    onDismiss()
                },
            )
            controller.playbackDevices.forEach { device ->
                val selected = if (pickingInitial) {
                    pendingId == device.id
                } else {
                    requestedId == "android:${device.id}"
                }
                val name = device.productName?.toString()?.takeIf { it.isNotBlank() }
                val type = AudioDeviceMonitor.typeLabel(device.type)
                ListItem(
                    headlineContent = { Text(name ?: type) },
                    supportingContent = if (name != null && name != type) {
                        { Text(type) }
                    } else {
                        null
                    },
                    leadingContent = {
                        Icon(deviceTypeIcon(device.type), contentDescription = null)
                    },
                    trailingContent = {
                        if (selected) {
                            Icon(
                                Icons.Filled.Check,
                                contentDescription = "已选择",
                                tint = MaterialTheme.colorScheme.primary,
                            )
                        }
                    },
                    modifier = Modifier.clickable {
                        if (pickingInitial) {
                            controller.pendingPlaybackDeviceId = device.id
                        } else {
                            controller.setPlaybackDevice(device.id)
                        }
                        onDismiss()
                    },
                )
            }
        }
    }
}

private fun deviceDisplayName(controller: AquaController, idString: String): String {
    val id = idString.removePrefix("android:").toIntOrNull()
    val device = id?.let { needle -> controller.playbackDevices.firstOrNull { it.id == needle } }
    return device?.productName?.toString()?.takeIf { it.isNotBlank() }
        ?: device?.let { AudioDeviceMonitor.typeLabel(it.type) }
        ?: idString
}

private fun deviceTypeIcon(type: Int): ImageVector = when (type) {
    android.media.AudioDeviceInfo.TYPE_BUILTIN_SPEAKER -> Icons.Filled.Speaker
    android.media.AudioDeviceInfo.TYPE_WIRED_HEADSET,
    android.media.AudioDeviceInfo.TYPE_WIRED_HEADPHONES -> Icons.Filled.Headset

    android.media.AudioDeviceInfo.TYPE_BLUETOOTH_A2DP,
    android.media.AudioDeviceInfo.TYPE_BLE_HEADSET -> Icons.Filled.BluetoothAudio

    android.media.AudioDeviceInfo.TYPE_USB_HEADSET,
    android.media.AudioDeviceInfo.TYPE_USB_DEVICE,
    android.media.AudioDeviceInfo.TYPE_USB_ACCESSORY -> Icons.Filled.Usb

    android.media.AudioDeviceInfo.TYPE_HDMI,
    android.media.AudioDeviceInfo.TYPE_DOCK,
    android.media.AudioDeviceInfo.TYPE_LINE_ANALOG,
    android.media.AudioDeviceInfo.TYPE_LINE_DIGITAL,
    android.media.AudioDeviceInfo.TYPE_AUX_LINE -> Icons.Filled.Speaker

    else -> Icons.Filled.GraphicEq
}

// =====================================================================
// 诊断：全部分类展示（时间一律 ms；槽计数按会话包长折算成 ms）
// =====================================================================

@Composable
private fun MetricsSection(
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

    MetricGroupCard("会话", Icons.Filled.Code, sessionMetrics(d, format, sessionDurationMs, requestedDevice, streamDevice))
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
        if (f.packetMs > 0) "${f.frameCount} 帧 / ${f.packetMs.f1()} ms" else "—",
    ),
    MetricEntry("流 / SSRC", "${f.streamId} / ${f.ssrc}", fullRow = true),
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
        MetricEntry("会话 ID", String.format(Locale.US, "%08x", f.sessionId)),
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
    MetricEntry("入队失败", d.txEnqueueFailures.f0(), rate = r.count(AquaCounter.TxEnqueueFailures)),
    MetricEntry("发送队列", d.txQueueDepth.f0()),
    MetricEntry("接收缺口", d.audioGapEvents.f0(), rate = r.count(AquaCounter.AudioGaps)),
    MetricEntry("缺口缺失帧", d.audioMissingFrames.f0(), rate = r.count(AquaCounter.AudioMissingFrames)),
    MetricEntry("格式错误包", d.malformedDatagrams.f0()),
    MetricEntry("来源异常包", d.unexpectedSenderDatagrams.f0()),
    MetricEntry("会话不符包", d.wrongSessionAcks.f0()),
    MetricEntry("负载不符包", d.audioPayloadMismatches.f0()),
    MetricEntry("非音频包", d.nonAudioDatagrams.f0()),
    MetricEntry("抖动均值", "${d.jitterMs.f2()} ms"),
    MetricEntry("路径底噪", "${d.baseDelayMs.f1()} ms"),
    MetricEntry("相对时延", "${d.transitMs.f1()} ms"),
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
        if (d.tailP99Ms < 0) "窗口未满" else "${d.tailP99Ms.f1()} ms",
    ),
    MetricEntry("尾部样本", d.tailSamples.f0()),
    MetricEntry("到达间隔", "${d.arrivalIntervalMs.f2()} ms"),
    MetricEntry("断流峰值", "${d.stallPeakMs.f1()} ms"),
    MetricEntry("最近断流", "${d.lastStallGapMs.f1()} ms"),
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
    MetricEntry("缓冲占用", "${(d.bufferOccupancy * 100).f1()}%"),
    MetricEntry("容量", "${d.capacityMs.f0()} ms"),
    MetricEntry("包长", "${d.packetMs.f2()} ms"),
    MetricEntry("target", "${d.targetMs.f1()} ms"),
    MetricEntry("lead", "${d.leadMs.f1()} ms"),
    MetricEntry("lead / target", String.format(Locale.US, "%.2f×", d.leadOverTarget)),
    MetricEntry("T_max", "${d.maxTargetMs.f1()} ms"),
    MetricEntry("T_max 余量", "${d.headroomMs.f1()} ms"),
    MetricEntry("几何地板", "${d.geometricFloorMs.f1()} ms"),
    MetricEntry("漂移地板", "${d.driftFloorMs.f1()} ms"),
    MetricEntry("初始 target", "${d.initTargetMs.f1()} ms"),
    MetricEntry("target 模式", d.targetModeLabel),
    MetricEntry("target 变化", d.targetChanges.f0()),
    MetricEntry("target 代次", d.targetGeneration.f0()),
    MetricEntry("已锚定", if (d.anchored) "是" else "否"),
    MetricEntry("起始深度", "${d.startLeadMs.f1()} ms"),
    MetricEntry("开播跳过", "${d.startSkipMs.f1()} ms"),
    MetricEntry("lead p50 / p99", "${d.leadP50Ms.f1()} / ${d.leadP99Ms.f1()} ms"),
    MetricEntry("播放速率比", String.format(Locale.US, "%.5f", d.rateRatio)),
    MetricEntry("水位 EWMA", "${d.blEwmaMs.f1()} ms"),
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
        MetricEntry("缺帧", "${(d.missingSlots * packetMs).f1()} ms", rate = r.ms(AquaCounter.MissingSlots, packetMs)),
        MetricEntry("掩盖", "${(d.concealedSlots * packetMs).f1()} ms", rate = r.ms(AquaCounter.Concealed, packetMs)),
        MetricEntry(
            "掩盖转静音",
            "${(d.saturatedSlots * packetMs).f1()} ms",
            rate = r.ms(AquaCounter.Saturated, packetMs),
        ),
        MetricEntry("源断档", "${(d.concealSourceSlots * packetMs).f1()} ms"),
        MetricEntry("网络丢包", "${(d.concealLossSlots * packetMs).f1()} ms"),
        MetricEntry("缺帧率", "${(d.missingRatio * 100).f3()}%"),
        MetricEntry("Fill 占空比", "${(d.fillDuty * 100).f2()}%"),
        MetricEntry("Fill 时长", "${(d.fillSlots * packetMs).f1()} ms"),
        MetricEntry("lead 超 2×target", d.leadOverDoubleTarget.f0()),
        MetricEntry("降水位次数", d.dropEvents.f0(), rate = r.count(AquaCounter.DropEvents)),
        MetricEntry("降水位跳过", "${(d.dropFrames * 1000.0 / sampleRate).f1()} ms"),
        MetricEntry("重锚次数", d.reanchorCount.f0(), rate = r.count(AquaCounter.Reanchor)),
        MetricEntry("前向重锚", d.forwardReanchors.f0(), rate = r.count(AquaCounter.ForwardReanchor)),
        MetricEntry("重启重锚", d.streamRestartReanchors.f0()),
        MetricEntry("最近重锚原因", d.reanchorReasonLabel, fullRow = true),
        MetricEntry("迟到", d.late.f0()),
        MetricEntry("越窗", d.outOfWindow.f0()),
        MetricEntry("解码失败", "${(d.decodeFailSlots * packetMs).f1()} ms"),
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
        MetricEntry("到达领先", "${d.arrivalAheadMs.f1()} ms"),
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
    MetricEntry("播放年龄 p50 / p99", "${d.playoutAgeMs.f1()} / ${d.playoutAgeP99Ms.f1()} ms", fullRow = true),
    MetricEntry("端到端", "${d.e2eMs.f1()} ms"),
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

private fun formatDuration(ms: Long): String {
    val totalSec = ms / 1000
    val h = totalSec / 3600
    val m = totalSec % 3600 / 60
    val s = totalSec % 60
    return if (h > 0) {
        String.format(Locale.US, "%d:%02d:%02d", h, m, s)
    } else {
        String.format(Locale.US, "%02d:%02d", m, s)
    }
}

private fun Long.f0(): String = String.format(Locale.US, "%d", this)

private fun Int.f0(): String = this.toString()

private fun Long.nsToMs(): String = String.format(Locale.US, "%.3f ms", this / 1_000_000.0)

private fun Long.fBytes(): String = when {
    this >= 1L shl 30 -> String.format(Locale.US, "%.2f GB", this / (1L shl 30).toDouble())
    this >= 1L shl 20 -> String.format(Locale.US, "%.2f MB", this / (1L shl 20).toDouble())
    this >= 1L shl 10 -> String.format(Locale.US, "%.1f KB", this / (1L shl 10).toDouble())
    else -> String.format(Locale.US, "%d B", this)
}

private fun Double.f0(): String = String.format(Locale.US, "%.0f", this)
private fun Double.f1(): String = String.format(Locale.US, "%.1f", this)
private fun Double.f2(): String = String.format(Locale.US, "%.2f", this)
private fun Double.f3(): String = String.format(Locale.US, "%.3f", this)

private fun Double.fRate(): String = when {
    this < 0.05 -> "0/s"
    this < 10.0 -> String.format(Locale.US, "%.1f/s", this)
    else -> String.format(Locale.US, "%.0f/s", this)
}

private fun Double.fBytesRate(): String = when {
    this >= 1e9 -> String.format(Locale.US, "%.2f GB/s", this / 1e9)
    this >= 1e6 -> String.format(Locale.US, "%.2f MB/s", this / 1e6)
    this >= 1e3 -> String.format(Locale.US, "%.1f KB/s", this / 1e3)
    else -> String.format(Locale.US, "%.0f B/s", this)
}

private fun AquaRates?.count(counter: AquaCounter): String? = this?.get(counter)?.fRate()

private fun AquaRates?.counts(vararg counters: AquaCounter): String? {
    if (this == null) return null
    val parts = counters.map { c -> this[c]?.fRate() }
    if (parts.all { it == null }) return null
    return parts.joinToString(" · ") { it ?: "—" }
}

private fun AquaRates?.bytes(counter: AquaCounter): String? = this?.get(counter)?.fBytesRate()

private fun AquaRates?.ms(counter: AquaCounter, packetMs: Double): String? =
    this?.get(counter)?.let { "${(it * packetMs).f1()} ms/s" }

@Preview(showBackground = true)
@Composable
private fun AquaScreenPreview() {
    AquaTheme {
        AquaScreen(remember { AquaController() })
    }
}
