package com.aquawius.aqua.ui

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Headphones
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaController
import com.aquawius.aqua.ui.theme.AquaTheme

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

@Preview(showBackground = true)
@Composable
private fun AquaScreenPreview() {
    AquaTheme {
        AquaScreen(remember { AquaController() })
    }
}
