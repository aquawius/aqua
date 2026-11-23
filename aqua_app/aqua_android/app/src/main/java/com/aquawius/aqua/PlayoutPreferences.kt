package com.aquawius.aqua

import android.content.SharedPreferences
import android.util.Log
import kotlin.math.roundToInt

/**
 * 播放参数的 SharedPreferences 持久化（`config_version=2`，毫秒口径）。
 *
 * 键与语义：
 * - `config_version` = 2：文件代际。读取时会把版本读出来并记日志（缺失或与当前代际
 *   不符时提示），但**不参与取值决策**：迁移仍逐键判断"新键优先、旧键回退"，避免
 *   只凭版本号跳过迁移而误丢用户参数。版本号因此是真实读取的代际标记，不是写死的装饰。
 * - 新键：`playout_capacity_ms` / `playout_startup_target_ms` /
 *   `playout_stall_peak_cap_ms` / `playout_stall_peak_decay_ms_per_sec` /
 *   `playout_stall_threshold_ms` / `playout_fixed_target_ms`。
 * - 旧键名 `jb_preset` / `jb_custom` **保留**（`preset.name` 与自定义开关的持久化
 *   格式没变，换名字只会让老用户丢档位）。
 *
 * 迁移规则（新键缺失时才读旧 `jb_*`）：
 * - capacity / startup / stall cap 旧值是**槽**：非 0 才按
 *   [PlayoutDefaults.LEGACY_SLOT_MS]（1000×175/48000）换算并四舍五入；旧 0 是
 *   旧版的"取 core 默认"，仍写 0（= 新 core 默认 110 / 11 / 44 ms），不是 0 ms。
 * - decay 本来就是 ms/s：>0 原样保留；0 = core 默认 20。
 * - 旧 stall 门槛是**包周期**：没有包时长无法换算，一律落成 auto（-1）。
 *   把旧的默认 5 包换成 18.2 ms 是错误迁移——auto 与旧默认语义等价且随 ptime 自适应。
 * - 旧 underrun penalty 已无实现，忽略。
 *
 * 非自定义模式下 `AquaController` 会用所选预设重新播种（预设是权威），所以这里
 * 迁移出的值只在 `jb_custom=true` 时生效；旧文件里"档位写着 Wi-Fi、数值是 core
 * 默认"的错位由预设播种修正。
 */
object PlayoutPreferences {
    const val CONFIG_VERSION = 2

    private const val TAG = "PlayoutPrefs"

    // ---- 新键（毫秒口径；键名是持久化格式，不要随 Kotlin 标识符改名）----
    const val KEY_CONFIG_VERSION = "config_version"
    const val KEY_CAPACITY_MS = "playout_capacity_ms"
    const val KEY_STARTUP_TARGET_MS = "playout_startup_target_ms"
    const val KEY_STALL_PEAK_CAP_MS = "playout_stall_peak_cap_ms"
    const val KEY_STALL_PEAK_DECAY_MS_PER_SEC = "playout_stall_peak_decay_ms_per_sec"
    const val KEY_STALL_THRESHOLD_MS = "playout_stall_threshold_ms"
    const val KEY_FIXED_TARGET_MS = "playout_fixed_target_ms"

    // ---- 旧键（只读迁移；不删除，保留一版方便降级排查）----
    private const val KEY_LEGACY_CAPACITY_SLOTS = "jb_capacity_slots"
    private const val KEY_LEGACY_STARTUP_SLOTS = "jb_min_target_slots"
    private const val KEY_LEGACY_STALL_PEAK_CAP_SLOTS = "jb_stall_peak_cap"
    private const val KEY_LEGACY_STALL_PEAK_DECAY = "jb_stall_peak_decay"
    private const val KEY_LEGACY_STALL_THRESHOLD_PACKETS = "jb_stall_threshold"

    // ---- 档位/自定义：键名保留（见文件头）----
    const val KEY_PRESET = "jb_preset"
    const val KEY_CUSTOM = "jb_custom"

    /** 一次读取的完整播放参数（原始值：0 = core 默认；门槛 -1 = auto）。 */
    data class Stored(
        val capacityMs: Int,
        val startupTargetMs: Int,
        val stallPeakCapMs: Int,
        val stallPeakDecayMsPerSec: Double,
        val stallThresholdMs: Int,
        val fixedTargetMs: Int,
        val preset: PlayoutPreset,
        val custom: Boolean,
    )

    fun load(prefs: SharedPreferences): Stored {
        // 代际只用于日志：若文件由旧/新版本写过，先留一条可检索记录；取值仍按
        // 新键优先、旧键回退，不因版本号跳过迁移（避免误丢用户参数）。
        val storedVersion = (prefs.all[KEY_CONFIG_VERSION] as? Number)?.toInt()
        if (storedVersion == null) {
            Log.i(TAG, "playout prefs have no $KEY_CONFIG_VERSION; reading keys with legacy fallback")
        } else if (storedVersion != CONFIG_VERSION) {
            Log.i(
                TAG,
                "playout prefs config_version=$storedVersion (expected $CONFIG_VERSION); " +
                    "reading keys with legacy fallback",
            )
        }
        val preset = prefs.getString(KEY_PRESET, null)
            ?.let { name -> PlayoutPreset.entries.firstOrNull { it.name == name } }
            ?: PlayoutPreset.WIFI
        val custom = prefs.getBoolean(KEY_CUSTOM, false)
        var migrated = false

        // 旧槽 → 毫秒：只有非 0 才换算；旧 0 保持 0（= core 默认）。
        fun slotsToMs(slots: Number?): Int? = slots?.let {
            migrated = true
            val value = it.toDouble()
            if (value > 0.0) (value * PlayoutDefaults.LEGACY_SLOT_MS).roundToInt() else 0
        }

        val capacityMs = intValue(prefs, KEY_CAPACITY_MS)
            ?: slotsToMs(prefs.all[KEY_LEGACY_CAPACITY_SLOTS] as? Number)
            ?: 0
        val startupTargetMs = intValue(prefs, KEY_STARTUP_TARGET_MS)
            ?: slotsToMs(prefs.all[KEY_LEGACY_STARTUP_SLOTS] as? Number)
            ?: 0
        val stallPeakCapMs = intValue(prefs, KEY_STALL_PEAK_CAP_MS)
            ?: slotsToMs(prefs.all[KEY_LEGACY_STALL_PEAK_CAP_SLOTS] as? Number)
            ?: 0
        val stallPeakDecayMsPerSec = doubleValue(prefs, KEY_STALL_PEAK_DECAY_MS_PER_SEC)
            ?: prefs.all[KEY_LEGACY_STALL_PEAK_DECAY]?.let { raw ->
                migrated = true
                // 旧值本来就是 ms/s：>0 原样保留；0 = 旧版"取 core 默认"。
                (raw as? Number)?.toDouble()?.takeIf { it > 0.0 } ?: 0.0
            }
            ?: 0.0
        val stallThresholdMs = intValue(prefs, KEY_STALL_THRESHOLD_MS)
            ?: prefs.all[KEY_LEGACY_STALL_THRESHOLD_PACKETS]?.let {
                migrated = true
                // 包周期 → auto：不猜毫秒（包时长随会话格式变）。
                PlayoutDefaults.STALL_THRESHOLD_AUTO_MS
            }
            ?: PlayoutDefaults.STALL_THRESHOLD_AUTO_MS
        val fixedTargetMs = intValue(prefs, KEY_FIXED_TARGET_MS) ?: 0

        if (migrated) {
            Log.i(
                TAG,
                "migrated legacy jb_* playout prefs to millisecond keys (config_version=$CONFIG_VERSION)",
            )
        }
        return Stored(
            capacityMs = capacityMs,
            startupTargetMs = startupTargetMs,
            stallPeakCapMs = stallPeakCapMs,
            stallPeakDecayMsPerSec = stallPeakDecayMsPerSec,
            stallThresholdMs = stallThresholdMs,
            fixedTargetMs = fixedTargetMs,
            preset = preset,
            custom = custom,
        )
    }

    /** 把播放参数写进调用方已有的 editor（与其它偏好同一个事务落盘）。 */
    fun write(editor: SharedPreferences.Editor, controller: AquaController): SharedPreferences.Editor =
        editor
            .putInt(KEY_CONFIG_VERSION, CONFIG_VERSION)
            .putInt(KEY_CAPACITY_MS, controller.capacityMs)
            .putInt(KEY_STARTUP_TARGET_MS, controller.startupTargetMs)
            .putInt(KEY_STALL_PEAK_CAP_MS, controller.stallPeakCapMs)
            // SharedPreferences 没有 putDouble：0.5 步进的滑块值在 Float 上可精确往返。
            .putFloat(
                KEY_STALL_PEAK_DECAY_MS_PER_SEC,
                controller.stallPeakDecayMsPerSec.toFloat(),
            )
            .putInt(KEY_STALL_THRESHOLD_MS, controller.stallThresholdMs)
            .putInt(KEY_FIXED_TARGET_MS, controller.fixedTargetMs)
            .putString(KEY_PRESET, controller.playoutPreset.name)
            .putBoolean(KEY_CUSTOM, controller.playoutCustom)

    // ---- 容错读取：类型不符 / 手改坏值返回 null（不抛 ClassCastException）----
    private fun intValue(prefs: SharedPreferences, key: String): Int? =
        when (val value = prefs.all[key]) {
            is Int -> value
            is Long -> value.toInt()
            is Float -> value.roundToInt()
            is Double -> value.roundToInt()
            is String -> value.toIntOrNull()
            else -> null
        }

    private fun doubleValue(prefs: SharedPreferences, key: String): Double? =
        when (val value = prefs.all[key]) {
            is Float -> value.toDouble()
            is Double -> value
            is Int -> value.toDouble()
            is Long -> value.toDouble()
            is String -> value.toDoubleOrNull()
            else -> null
        }
}
