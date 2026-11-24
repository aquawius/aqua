package com.aquawius.aqua.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Person
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedCard
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaController
import com.aquawius.aqua.PlaybackPreset
import com.aquawius.aqua.PlaybackSettings
import com.aquawius.aqua.ui.theme.AquaTheme
import java.util.Locale
import kotlin.math.roundToInt

/**
 * 高级：延迟预设 + 播放窗口微调 + 播放开关 + 连接身份。
 *
 * 所有时间量都是毫秒（与 CLI 的 `--*-ms` 同义）；播放参数是连接属性，
 * 改动在下次连接生效。参数非法时由 core 在 start 前拒绝并给出原因。
 */
@Composable
fun AdvancedScreen(controller: AquaController, modifier: Modifier = Modifier) {
    Column(
        modifier = modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        SectionHeader("网络环境预设")
        PresetCard(controller)

        SectionHeader("播放窗口（毫秒）")
        OutlinedCard(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(horizontal = 16.dp, vertical = 4.dp)) {
                ParamSlider(
                    label = "缓冲容量",
                    valueText = "${controller.playback.capacityMs} ms",
                    tip = "水位上限，不是实际延迟；过小会被 core 按会话包长拒绝。",
                    value = controller.playback.capacityMs.toFloat(),
                    range = 15f..2000f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback { it.copy(capacityMs = v.roundToInt()) }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "起步目标",
                    valueText = "${controller.playback.startupTargetMs} ms",
                    tip = "开播时至少攒到该水位；只影响开播，不是运行期硬下限。",
                    value = controller.playback.startupTargetMs.toFloat(),
                    range = 0f..600f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback { it.copy(startupTargetMs = v.roundToInt()) }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "断流峰值上限",
                    valueText = when (controller.playback.stallPeakCapMs) {
                        -1 -> "默认 44 ms"
                        0 -> "关闭"
                        else -> "${controller.playback.stallPeakCapMs} ms"
                    },
                    tip = "一次孤立断流最多把 target 抬多高；-1 = 策略默认 44，0 = 关闭。",
                    value = controller.playback.stallPeakCapMs.toFloat(),
                    range = -1f..500f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback { it.copy(stallPeakCapMs = v.roundToInt()) }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "断流峰值衰减",
                    valueText = "${controller.playback.stallPeakDecayMsPerSec.f1()} ms/s",
                    tip = "峰值遗忘速度；越小记得越久，0 = 永久保持。",
                    value = controller.playback.stallPeakDecayMsPerSec.toFloat(),
                    range = 0f..100f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback {
                            it.copy(stallPeakDecayMsPerSec = snapHalf(v))
                        }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "断流判定门槛",
                    valueText = thresholdText(controller.playback.stallThresholdMs),
                    tip = "-1 = auto（约 5 个包长，最低 15 ms）；0 = 关闭检测；>0 = 精确毫秒门。",
                    value = controller.playback.stallThresholdMs.toFloat(),
                    range = -1f..300f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback { it.copy(stallThresholdMs = v.roundToInt()) }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "固定 target",
                    valueText = if (controller.playback.fixedTargetMs == 0) {
                        "自适应"
                    } else {
                        "${controller.playback.fixedTargetMs} ms"
                    },
                    tip = "0 = 自适应；>0 关闭全部自适应评估，必须 < 容量 − 20 ms。",
                    value = controller.playback.fixedTargetMs.toFloat(),
                    range = 0f..1000f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback { it.copy(fixedTargetMs = v.roundToInt()) }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "手工 target 下限",
                    valueText = if (controller.playback.floorTargetMs == 0) {
                        "关闭"
                    } else {
                        "${controller.playback.floorTargetMs} ms"
                    },
                    tip = "持续抬高稳态 target；仅精确媒体路径生效，与固定 target 互斥。",
                    value = controller.playback.floorTargetMs.toFloat(),
                    range = 0f..1000f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback { it.copy(floorTargetMs = v.roundToInt()) }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "stall 事件阈值",
                    valueText = if (controller.playback.stallEventEvalThresholdMs == 0) {
                        "关闭"
                    } else {
                        "${controller.playback.stallEventEvalThresholdMs} ms"
                    },
                    tip = "断流峰值超过它时立即评估 target，不再等 5s 周期；0 = 关闭事件触发。",
                    value = controller.playback.stallEventEvalThresholdMs.toFloat(),
                    range = 0f..200f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback {
                            it.copy(stallEventEvalThresholdMs = v.roundToInt())
                        }
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "stall 事件间隔",
                    valueText = "${controller.playback.stallEventEvalIntervalMs} ms",
                    tip = "两次事件评估的最小真实间隔，避免连续触发把评估变成逐包。",
                    value = controller.playback.stallEventEvalIntervalMs.toFloat(),
                    range = 100f..5000f,
                    enabled = controller.playbackSlidersEnabled,
                    onValueChange = { v ->
                        controller.updatePlayback {
                            it.copy(stallEventEvalIntervalMs = v.roundToInt())
                        }
                    },
                )
            }
        }
        Text(
            if (controller.playbackSlidersEnabled) {
                "自定义模式：改动于下次连接生效。"
            } else {
                "当前套用预设「${controller.playbackPreset.label}」；开启自定义后可逐项微调。"
            },
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        SectionHeader("播放开关")
        OutlinedCard(Modifier.fillMaxWidth()) {
            Column {
                ToggleRow(
                    title = "掩盖",
                    subtitle = "PCM 渲染器 + Opus PLC；关 = 缺帧直接静音",
                    checked = controller.playback.concealment,
                    onCheckedChange = { controller.setConcealment(it) },
                )
                InsetDivider()
                ToggleRow(
                    title = "拼接 crossfade",
                    subtitle = "关 = 整包硬拼接（bit-exact A/B 用）",
                    checked = controller.playback.splice,
                    onCheckedChange = { controller.setSplice(it) },
                )
                InsetDivider()
                ToggleRow(
                    title = "速率控制",
                    subtitle = "±1% 连续执行器，只修缓慢时钟漂移",
                    checked = controller.playback.rateControl,
                    onCheckedChange = { controller.setRateControl(it) },
                )
            }
        }

        SectionHeader("连接")
        OutlinedCard(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(horizontal = 16.dp, vertical = 12.dp)) {
                OutlinedTextField(
                    value = controller.clientName,
                    onValueChange = {
                        controller.clientName = it.take(AquaController.CORE_MAX_CLIENT_NAME_BYTES)
                    },
                    label = { Text("客户端名称") },
                    singleLine = true,
                    leadingIcon = { Icon(Icons.Filled.Person, contentDescription = null) },
                    modifier = Modifier.fillMaxWidth(),
                )
                OutlinedTextField(
                    value = controller.udpPortOverride,
                    onValueChange = {
                        controller.udpPortOverride = it.filter(Char::isDigit).take(5)
                    },
                    label = { Text("UDP 端口覆盖") },
                    supportingText = { Text("留空 = 用服务器通告的端口") },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(top = 12.dp),
                )
            }
        }

        OutlinedButton(
            onClick = { controller.restoreDefaults() },
            modifier = Modifier.fillMaxWidth(),
        ) {
            Icon(Icons.Filled.Refresh, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text("恢复默认值")
        }

        HorizontalDivider()
        LogBox(controller)
    }
}

@Composable
private fun PresetCard(controller: AquaController) {
    val presets = PlaybackPreset.entries
    val index = presets.indexOf(controller.playbackPreset).coerceAtLeast(0)
    val selected = presets[index]
    OutlinedCard(Modifier.fillMaxWidth()) {
        Column(
            Modifier.padding(horizontal = 16.dp, vertical = 12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Slider(
                value = index.toFloat(),
                onValueChange = { v ->
                    val picked = presets[v.roundToInt().coerceIn(0, presets.lastIndex)]
                    if (picked != controller.playbackPreset) {
                        controller.applyPlaybackPreset(picked)
                    }
                },
                valueRange = 0f..presets.lastIndex.toFloat(),
                steps = presets.lastIndex - 1,
                enabled = !controller.playbackCustom,
                modifier = Modifier
                    .fillMaxWidth()
                    .semantics { stateDescription = selected.label },
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    "延迟更低",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Text(
                    selected.label,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                    color = MaterialTheme.colorScheme.primary,
                )
                Text(
                    "更抗网络",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Surface(
                color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f),
                shape = MaterialTheme.shapes.small,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    if (controller.playbackCustom) {
                        "自定义配置：下方滑块逐项覆盖预设；关闭「自定义配置」会回到" +
                            "「${controller.playbackPreset.label}」的整组值。"
                    } else {
                        selected.description
                    },
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
                )
            }
            HorizontalDivider()
            ToggleRow(
                title = "自定义配置",
                subtitle = "不使用预设，逐项微调",
                checked = controller.playbackCustom,
                onCheckedChange = { controller.setPlaybackCustomEnabled(it) },
                contentPadding = PaddingValues(vertical = 4.dp),
            )
        }
    }
}

@Composable
private fun ToggleRow(
    title: String,
    subtitle: String,
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    contentPadding: PaddingValues = PaddingValues(horizontal = 16.dp, vertical = 12.dp),
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(contentPadding),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f).padding(end = 16.dp)) {
            Text(title, style = MaterialTheme.typography.bodyMedium)
            Text(
                subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Switch(checked = checked, onCheckedChange = onCheckedChange)
    }
}

@Composable
private fun InsetDivider() {
    HorizontalDivider(modifier = Modifier.padding(start = 16.dp))
}

@Composable
private fun LogBox(controller: AquaController) {
    OutlinedCard(
        modifier = Modifier
            .fillMaxWidth()
            .height(200.dp),
    ) {
        val listState = rememberLazyListState()
        LaunchedEffect(controller.log.size) {
            if (controller.log.isNotEmpty()) {
                listState.scrollToItem(controller.log.size - 1)
            }
        }
        if (controller.log.isEmpty()) {
            Text(
                "暂无日志",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier
                    .padding(12.dp)
                    .align(Alignment.Start),
            )
        } else {
            LazyColumn(
                state = listState,
                modifier = Modifier
                    .fillMaxSize()
                    .padding(horizontal = 12.dp, vertical = 8.dp),
            ) {
                items(controller.log) { line ->
                    Text(
                        text = line,
                        style = MaterialTheme.typography.labelSmall,
                        fontFamily = FontFamily.Monospace,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 2.dp),
                    )
                }
            }
        }
    }
}

@Composable
private fun SectionHeader(text: String) {
    Text(
        text,
        style = MaterialTheme.typography.titleSmall,
        fontWeight = FontWeight.Medium,
        color = MaterialTheme.colorScheme.primary,
    )
}

/** 滑块行：参数名 + 当前值 + 滑块 + 一句说明。 */
@Composable
private fun ParamSlider(
    label: String,
    valueText: String,
    tip: String,
    value: Float,
    range: ClosedFloatingPointRange<Float>,
    onValueChange: (Float) -> Unit,
    enabled: Boolean = true,
) {
    Column(Modifier.padding(vertical = 8.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                label,
                style = MaterialTheme.typography.bodyMedium,
                color = if (enabled) {
                    MaterialTheme.colorScheme.onSurface
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                },
            )
            Text(
                valueText,
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.Medium,
                color = MaterialTheme.colorScheme.primary,
            )
        }
        Slider(
            value = value,
            onValueChange = onValueChange,
            valueRange = range,
            enabled = enabled,
            modifier = Modifier
                .fillMaxWidth()
                .semantics { stateDescription = valueText },
        )
        Surface(
            color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f),
            shape = MaterialTheme.shapes.small,
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 4.dp),
        ) {
            Text(
                tip,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
            )
        }
    }
}

private fun thresholdText(value: Int): String = when {
    value < 0 -> "自动"
    value == 0 -> "关闭"
    else -> "$value ms"
}

private fun snapHalf(v: Float): Double = (v * 2f).roundToInt() / 2.0

private fun Double.f1(): String = String.format(Locale.US, "%.1f", this)

@Preview(showBackground = true)
@Composable
private fun AdvancedScreenPreview() {
    AquaTheme {
        AdvancedScreen(remember { AquaController(initialPlayback = PlaybackSettings()) })
    }
}
