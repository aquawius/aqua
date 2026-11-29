package com.aquawius.aqua.ui

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Autorenew
import androidx.compose.material.icons.filled.BluetoothAudio
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Headphones
import androidx.compose.material.icons.filled.Headset
import androidx.compose.material.icons.filled.Speaker
import androidx.compose.material.icons.filled.Usb
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaController
import com.aquawius.aqua.AudioDeviceMonitor

/** 播放设备选择弹层：跟随系统 + 各输出设备。 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun PlaybackDevicePicker(controller: AquaController, onDismiss: () -> Unit) {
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

internal fun deviceDisplayName(controller: AquaController, idString: String): String {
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
