package com.aquawius.aqua

/**
 * 播放窗口的纯联动规则（预设/自定义 + 容量/起步/target 下限的 coerce 联动）。
 * 无 Android 依赖、无 Compose 状态：输入当前 [PlaybackSettings] 与意图值，
 * 返回新值；[AquaController] 只负责把结果写回可观察状态与记日志。
 *
 * 联动口径与 core 的起步上限 / T_max 约束一致（见各函数注释），
 * 目的是让用户在界面上填不出"连接时必然被 core 拒绝"的组合。
 */
object PlaybackWindowModel {
    /** 播放窗口滑块的结构边界（毫秒）。 */
    const val MIN_CAPACITY_MS = 15
    const val MAX_CAPACITY_MS = 2000
    const val MAX_STARTUP_TARGET_MS = 600
    const val TARGET_HEADROOM_MS = 20

    fun maxTargetFor(capacityMs: Int): Int =
        (capacityMs - TARGET_HEADROOM_MS - 1).coerceAtLeast(0)

    fun applyPreset(preset: PlaybackPreset, current: PlaybackSettings): PlaybackSettings =
        preset.applyTo(current)

    /**
     * 容量是窗口的物理上限；改小它时必须同时收窄依赖它的两项：
     * - 起步目标不能超过容量的 2/3（core 的起步上限）；
     * - target 下限必须严格小于容量 − 20 ms。
     * 这里主动收窄，而不是等连接时被 core 拒绝。
     */
    fun updateCapacity(current: PlaybackSettings, value: Int): PlaybackSettings {
        val capacity = value.coerceIn(MIN_CAPACITY_MS, MAX_CAPACITY_MS)
        val maxStartup = capacity * 2 / 3
        val maxTarget = maxTargetFor(capacity)
        return current.copy(
            capacityMs = capacity,
            startupTargetMs = current.startupTargetMs.coerceAtMost(maxStartup),
            floorTargetMs = current.floorTargetMs.coerceIn(0, maxTarget),
        )
    }

    /**
     * 起步目标只能落在容量的 2/3 以内。把它调大时容量自动跟上（至少 1.5×），
     * 这就是界面上"起步变大、容量跟着动"的那条联动。
     */
    fun updateStartupTarget(current: PlaybackSettings, value: Int): PlaybackSettings {
        val startup = value.coerceIn(0, MAX_STARTUP_TARGET_MS)
        val neededCapacity = ((startup * 3 + 1) / 2).coerceAtMost(MAX_CAPACITY_MS)
        val capacity = maxOf(current.capacityMs, neededCapacity)
        val maxStartup = capacity * 2 / 3
        return current.copy(
            startupTargetMs = startup.coerceAtMost(maxStartup),
            capacityMs = capacity,
        )
    }

    /**
     * 手工 target 下限必须严格小于 T_max；调大时容量自动跟上，
     * 避免用户先填一个必然被拒绝的值。
     */
    fun updateFloorTarget(current: PlaybackSettings, value: Int): PlaybackSettings {
        val floor = value.coerceAtLeast(0)
        if (floor == 0) {
            return current.copy(floorTargetMs = 0)
        }
        val capacity = maxOf(
            current.capacityMs, (floor + TARGET_HEADROOM_MS + 1)
                .coerceAtMost(MAX_CAPACITY_MS)
        )
        val maxTarget = maxTargetFor(capacity)
        return current.copy(
            capacityMs = capacity,
            floorTargetMs = floor.coerceAtMost(maxTarget),
        )
    }
}
