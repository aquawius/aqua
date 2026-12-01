package com.aquawius.aqua.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Check
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExposedDropdownMenuAnchorType
import androidx.compose.material3.ExposedDropdownMenuBox
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedCard
import androidx.compose.material3.OutlinedTextField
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
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaController
import com.aquawius.aqua.CodecPreference
import com.aquawius.aqua.PacketPreference
import com.aquawius.aqua.StreamSettings

/**
 * 连接表单：地址/端口是输入框；编码、打包时长、Opus 码率是与设置页一致的
 * 无边框选择行（标题 + 说明 + 右侧当前值，无下三角）。连接后整体锁定。
 */
@Composable
internal fun ConnectionForm(controller: AquaController, enabled: Boolean) {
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
        Column(
            Modifier
                .weight(1f)
                .padding(end = 16.dp)
        ) {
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
