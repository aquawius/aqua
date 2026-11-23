package com.aquawius.aqua.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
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
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import com.aquawius.aqua.AquaController
import com.aquawius.aqua.PlayoutPreset
import com.aquawius.aqua.ui.theme.AquaTheme
import java.util.Locale
import kotlin.math.roundToInt

/**
 * 高级：对齐 CLI 的可调参数（实时指标在主页；应用日志在设置页；native 日志走 logcat，tag: aqua）。
 *
 * 分三块，顺序即推荐的使用顺序：
 *  1. 网络环境预设 —— 按链路类型一键套一组参数（值来自实测到达间隙的推荐起点）；
 *  2. 播放窗口 —— 毫秒口径的容量 / 起步目标 / 断流应对 / 固定目标，每项都带说明；
 *  3. 连接 —— 与播放窗口无关的连接参数。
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
        // 本页参数一律毫秒口径，与 ptime 解耦；槽只存在于主页诊断（显示用）。
        Text(
            "本页播放参数一律以毫秒计，与打包时长（ptime）解耦：同一个 26 ms 在 2 ms / 5 ms / 10 ms 包下都是 26 ms。\n" +
                    "0 = 采用 core 默认值（容量 110 / 起步 11 / 断流上限 44 / 衰减 20 ms/s）；" +
                    "断流门槛 -1 = 自动、0 = 关闭。改动于下次连接生效。",
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        PresetCard(controller)

        SectionHeader("播放窗口")
        OutlinedCard(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(horizontal = 16.dp, vertical = 4.dp)) {
                ParamSlider(
                    label = "缓冲容量",
                    valueText = if (controller.capacityMs == 0) {
                        "默认 110 ms"
                    } else {
                        "${controller.capacityMs} ms"
                    },
                    tip = "环形缓冲的「容量」（吸收抖动与断流的上限），不等于实际延迟。\n" +
                            "稳态延迟由「起步目标」与自适应评估决定，所以 110 ms 的容量不代表 110 ms 的延迟。\n" +
                            "容量决定的是「水位能涨到多高」以及断流时还剩多少余量；\n" +
                            "自动 target 的运行期上限是 T_max = capacity − ceil(20 ms/ptime)，\n" +
                            "不再是容量的 2/3（2/3 只约束起步 target）。\n" +
                            "core 按会话 ptime 把容量换算成槽并要求 4..512 槽：\n" +
                            "太小会被拒（如 58 ms 在 20 ms 包下只有 3 槽），太大也会被拒\n" +
                            "（2 ms 包下 1024 ms 已是 512 槽上限）。\n" +
                            "毫秒口径与 ptime 解耦：同一个 110 ms 在 2 ms / 5 ms / 10 ms 包下都是 110 ms。\n" +
                            "调大：抖动与断流的吸收能力更强（上限更高，不是延迟更高）。\n" +
                            "调小：上限更低、抗断流能力下降。\n" +
                            "反向联动：调小容量时，「起步目标」会被压到容量的一半以内，" +
                            "「固定目标」压到容量 − 20 ms 以下。\n" +
                            "0 = 默认 110 ms。",
                    value = controller.capacityMs.toFloat(),
                    range = 0f..2000f,
                    enabled = controller.playoutSlidersEnabled,
                    onValueChange = { controller.updateCapacityMs(it.roundToInt()) },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "起步目标",
                    valueText = if (controller.startupTargetMs == 0) {
                        "默认 11 ms"
                    } else {
                        "${controller.startupTargetMs} ms"
                    },
                    tip = "自动 target 的起步抬升量：开播时 target 至少抬到这里" +
                            "（再与会话几何地板取大）。\n" +
                            "只影响开播，不是运行期硬下限（运行期下限仍由几何 / 漂移地板合成）。\n" +
                            "与「缓冲容量」按 1:2 联动：调整本项时容量自动跟随至不小于其 2 倍，" +
                            "否则起步 target 会被容量的 2/3 起步上限截断而无法生效。\n" +
                            "「固定目标」>0 时本项不参与。\n" +
                            "0 = 默认 11 ms。",
                    value = controller.startupTargetMs.toFloat(),
                    range = 0f..600f,
                    enabled = controller.playoutSlidersEnabled,
                    onValueChange = { controller.updateStartupTargetMs(it.roundToInt()) },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "断流应对上限",
                    valueText = if (controller.stallPeakCapMs == 0) {
                        "默认 44 ms"
                    } else {
                        "${controller.stallPeakCapMs} ms"
                    },
                    tip = "断流（到达间隔突增）期间允许追加的水位上限，默认 44 ms。\n" +
                            "毫秒口径与 ptime 解耦：58 ms 在 2 ms / 5 ms 包下都是 58 ms。\n" +
                            "调大：可覆盖更长的断流间隙，断流结束后延迟回落所需时间更长。\n" +
                            "调小：延迟回落更快，中等长度的断流可能转为欠载。\n" +
                            "0 = 默认 44 ms（本页 0 = 默认，不是关闭）。",
                    value = controller.stallPeakCapMs.toFloat(),
                    range = 0f..500f,
                    enabled = controller.playoutSlidersEnabled,
                    onValueChange = {
                        controller.markPlayoutCustom()
                        controller.stallPeakCapMs = it.roundToInt()
                    },
                )
                HorizontalDivider()
                // 本项的方向最容易读反：标签像"时长"，数值却是速率，而且**越小记得越久**。
                // 所以说明里直接用当前值算出"多久忘光"，方向一眼可见；两个被除数（40 / 170 ms）
                // 是断流间隙本身（绝对毫秒），与音频格式无关。
                val decayForTip = if (controller.stallPeakDecayMsPerSec == 0.0) {
                    20.0
                } else {
                    controller.stallPeakDecayMsPerSec
                }
                ParamSlider(
                    label = "断流记忆衰减",
                    valueText = if (controller.stallPeakDecayMsPerSec == 0.0) {
                        "默认 20.0 ms/s"
                    } else {
                        "${halfText(controller.stallPeakDecayMsPerSec)} ms/s"
                    },
                    tip = "断流峰值「被遗忘」的速度：每过 1 秒没有新断流，记住的峰值就减掉这么多。\n" +
                            "因此数值越小、记得越久。按当前 " +
                            "${halfText(decayForTip)} ms/s：40 ms 的断流要约 " +
                            "${halfText(40.0 / decayForTip)} 秒才忘光，170 ms 的事故约 " +
                            "${halfText(170.0 / decayForTip)} 秒。\n" +
                            "调小：断流稀疏的网络能跨两次断流记住上次的教训，代价是大断流后水位回落更慢。\n" +
                            "调大：水位回落更快，但两次断流之间水位可能掉得过低而再次欠载。\n" +
                            "0 = 默认 20.0 ms/s。",
                    value = controller.stallPeakDecayMsPerSec.toFloat(),
                    range = 0f..100f,
                    enabled = controller.playoutSlidersEnabled,
                    onValueChange = {
                        controller.markPlayoutCustom()
                        controller.stallPeakDecayMsPerSec = snapHalf(it)
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "断流判定门槛",
                    valueText = when {
                        controller.stallThresholdMs < 0 -> "自动"
                        controller.stallThresholdMs == 0 -> "关闭"
                        else -> "${controller.stallThresholdMs} ms"
                    },
                    tip = "到达间隔超过该值判为断流，该间隙不计入 J（抖动估计）。\n" +
                            "-1 = 自动（默认）：max(5 × 包时长, 15 ms)，随会话 ptime 自适应；\n" +
                            "0 = 关检测（所有间隙计入 J，回到裸 RFC 3550）；" +
                            ">0 = 精确毫秒门（不套 15 ms 地板）。\n" +
                            "通常无需调整：调低会把正常发包误判为断流，调高会使真实断流被按抖动处理。",
                    value = controller.stallThresholdMs.toFloat(),
                    range = -1f..300f,
                    enabled = controller.playoutSlidersEnabled,
                    onValueChange = {
                        controller.markPlayoutCustom()
                        controller.stallThresholdMs = it.roundToInt()
                    },
                )
                HorizontalDivider()
                ParamSlider(
                    label = "固定目标",
                    valueText = if (controller.fixedTargetMs == 0) {
                        "自适应"
                    } else {
                        "${controller.fixedTargetMs} ms"
                    },
                    tip = "0 = 自适应（默认，推荐）。\n" +
                            ">0 = 固定 target：关闭全部自适应评估（周期网格 / stall 事件触发 / " +
                            "涨跌票 / reserve / 漂移地板），按该毫秒值起步并保持。\n" +
                            "必须严格小于「容量 − 20 ms」（默认容量 110 ms ⇒ 上限 89 ms）；" +
                            "固定模式下「起步目标」不参与。\n" +
                            "只用于 A/B 对照或明确知道链路需要固定延迟的场景；" +
                            "低于几何地板时每拍欠载是预期代价。\n" +
                            "0 = 自适应。",
                    value = controller.fixedTargetMs.toFloat(),
                    range = 0f..1000f,
                    enabled = controller.playoutSlidersEnabled,
                    onValueChange = { controller.updateFixedTargetMs(it.roundToInt()) },
                )
            }
        }
        Text(
            if (controller.playoutSlidersEnabled) {
                "自定义模式：改动于下次连接生效，不影响当前播放。"
            } else {
                "当前套用预设「${controller.playoutPreset.label}」，下方参数由预设统一赋值。" +
                        "如需逐项微调，请开启「自定义配置」。改动于下次连接生效。"
            },
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        SectionHeader("连接")
        OutlinedCard(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(horizontal = 16.dp, vertical = 4.dp)) {
                ParamSlider(
                    label = "握手间隔",
                    valueText = if (controller.heartbeatHandshakeIntervalMs == 0) "默认 1000 ms" else "${controller.heartbeatHandshakeIntervalMs} ms",
                    tip = "仅建连前生效的心跳重试间隔；建连后固定 1000 ms。连续 3 个间隔收不到 ACK 即判建连失败且不重试，设得越小握手越脆弱，一般保持默认。",
                    value = controller.heartbeatHandshakeIntervalMs.toFloat(),
                    range = 0f..2000f,
                    onValueChange = { controller.heartbeatHandshakeIntervalMs = it.toInt() },
                )
                HorizontalDivider(Modifier.padding(top = 4.dp))
                OutlinedTextField(
                    value = controller.clientName,
                    // 限长到 core 的硬上限（服务端 Connect 会拒更长的名字）。
                    // 用 take 而非 isError 反馈：超长名字本来就无合法用途，直接截断。
                    onValueChange = {
                        controller.clientName = it.take(AquaController.CORE_MAX_CLIENT_NAME_BYTES)
                    },
                    label = { Text("名称") },
                    supportingText = { Text("服务端显示的客户端标识") },
                    singleLine = true,
                    leadingIcon = { Icon(Icons.Filled.Person, contentDescription = null) },
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(top = 12.dp, bottom = 4.dp),
                )
                OutlinedTextField(
                    value = controller.udpForcePort,
                    onValueChange = {
                        controller.udpForcePort = it.filter { c -> c.isDigit() }.take(5)
                    },
                    label = { Text("UDP 端口覆盖") },
                    supportingText = { Text("覆盖服务器通告的UDP端口，用于NAT/端口映射场景") },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(top = 4.dp, bottom = 12.dp),
                )
            }
        }

        Text(
            "连接成功后自动保存",
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        OutlinedButton(
            onClick = { controller.restoreDefaults() },
            modifier = Modifier.fillMaxWidth(),
        ) {
            Icon(Icons.Filled.Refresh, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text("恢复默认值")
        }

        // ---- 应用事件日志（用户视角；系统级日志级别在设置页）----
        HorizontalDivider()
        LogBox(controller)
    }
}

/**
 * 网络环境预设：滑块从左到右 = 延迟从小到大 / 网络从优良到恶劣。
 *
 * 选中态是**显式事实**（[AquaController.playoutPreset]），不是"反推当前参数等于哪个
 * 预设"：反推会让说明文字随下面的滑块拖动来回变长变短，整页跟着跳。
 * 自定义开关打开时本滑块锁定（改下面的高级滑块）；关闭时下面的高级滑块锁定
 * （由本滑块整体赋值）。
 */
@Composable
private fun PresetCard(controller: AquaController) {
    val presets = PlayoutPreset.entries
    val index = presets.indexOf(controller.playoutPreset).coerceAtLeast(0)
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
                    if (picked != controller.playoutPreset) {
                        controller.applyPlayoutPreset(picked)
                    }
                },
                valueRange = 0f..(presets.lastIndex).toFloat(),
                steps = presets.lastIndex - 1, // 档位数 - 2（首尾各算一档）
                enabled = !controller.playoutCustom,
                // TalkBack 读滑块默认只报百分比；报出档位名才有用。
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
            // 与下面高级滑块同一款 tips 小块：一句话要点 + 完整说明。
            Surface(
                color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f),
                shape = MaterialTheme.shapes.small,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(Modifier.padding(horizontal = 10.dp, vertical = 8.dp)) {
                    Text(
                        selected.hint,
                        style = MaterialTheme.typography.bodySmall,
                        fontWeight = FontWeight.Medium,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    Text(
                        selected.summary,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(top = 4.dp),
                    )
                }
            }
            HorizontalDivider()
            SettingSwitchInline(
                title = "自定义配置",
                subtitle = "使用自定义的微调选项，不使用预设",
                checked = controller.playoutCustom,
                onCheckedChange = { controller.setPlayoutCustomEnabled(it) },
            )
        }
    }
}

/** 紧凑开关行（与设置页同一语义，只是排版更紧）。 */
@Composable
private fun SettingSwitchInline(
    title: String,
    subtitle: String,
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.bodyMedium)
            Text(
                subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        androidx.compose.material3.Switch(
            checked = checked,
            onCheckedChange = onCheckedChange,
        )
    }
}

/** 滑块值吸附到 0.5 步进；0 保持可达（= "用 core 默认值"）。 */
private fun snapHalf(v: Float): Double = (v * 2f).roundToInt() / 2.0

/** 0.5 步进值的显示（整数不带小数点）。 */
private fun halfText(v: Double): String =
    if (v == v.roundToInt().toDouble()) String.format(Locale.US, "%d", v.toInt())
    else String.format(Locale.US, "%.1f", v)

/** 日志框：等宽字体日志列表，自动滚动到底部。 */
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

/** 滑块行：参数名 + 当前值 + 滑块 + 说明块（tip = 调什么 + 调大调小的代价）。
 *  [enabled] = false（套用预设中）时整行禁用：预设是一组配套值，逐项改会让它
 *  失去意义；要微调先切到「自定义」。 */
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
            // TalkBack 读滑块默认只报百分比；把真实值（"26 ms"）报出去才有用。
            modifier = Modifier
                .fillMaxWidth()
                .semantics { stateDescription = valueText },
        )
        // tip 用独立底色块呈现：与数值行区分开，扫描时更容易跳过或停留。
        Surface(
            color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f),
            shape = MaterialTheme.shapes.small,
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 6.dp),
        ) {
            Text(
                tip,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(horizontal = 10.dp, vertical = 8.dp),
            )
        }
    }
}

@Preview(showBackground = true)
@Composable
private fun AdvancedScreenPreview() {
    AquaTheme {
        AdvancedScreen(remember { AquaController() })
    }
}
