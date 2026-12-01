package com.aquawius.aqua

import com.aquawius.aqua.native.AquaStateDiag
import org.junit.Test

/**
 * Dependency-free JVM checks for the audited Android boundary rules.
 * Run main() from the module's unit-test runtime classpath; no Android object is created.
 */
fun main() {
    var checks = 0
    fun equal(name: String, expected: Any?, actual: Any?) {
        ++checks
        check(expected == actual) { "$name: expected <$expected>, got <$actual>" }
    }

    val truncate = ::truncateJniUtf8
    equal("empty budget", "", truncate("abc", 0))
    equal("negative budget", "", truncate("abc", -1))
    equal("ascii exact", "abc", truncate("abc", 3))
    equal("ascii truncated", "ab", truncate("abc", 2))
    equal("NUL is one standard UTF-8 byte", "\u0000", truncate("\u0000", 1))
    equal(
        "NUL plus supplementary boundary", "\u0000" + "😀".repeat(31),
        truncate("\u0000" + "😀".repeat(32), AquaController.CORE_MAX_CLIENT_NAME_BYTES)
    )
    equal("two-byte boundary excluded", "", truncate("é", 1))
    equal("two-byte boundary included", "é", truncate("é", 2))
    equal("three-byte boundary excluded", "", truncate("中", 2))
    equal("three-byte boundary included", "中", truncate("中", 3))
    equal("four-byte boundary excluded", "", truncate("😀", 3))
    equal("four-byte boundary included", "😀", truncate("😀", 4))
    equal(
        "plane 1 boundary included", String(Character.toChars(0x10000)),
        truncate(String(Character.toChars(0x10000)), 4)
    )
    equal(
        "unicode maximum included", String(Character.toChars(0x10FFFF)),
        truncate(String(Character.toChars(0x10FFFF)), 4)
    )
    equal("mixed code points are not split", "Aé", truncate("Aé中😀", 5))
    equal("mixed exact BMP end", "Aé中", truncate("Aé中😀", 6))
    equal("supplementary does not fit one-byte remainder", "Aé中", truncate("Aé中😀", 7))
    equal("supplementary does not fit two-byte remainder", "Aé中", truncate("Aé中😀", 8))
    equal("supplementary does not fit three-byte remainder", "Aé中", truncate("Aé中😀", 9))
    equal("mixed exact supplementary end", "Aé中😀", truncate("Aé中😀", 10))
    equal(
        "128-byte client name fits 32 supplementary characters", "😀".repeat(32),
        truncate("😀".repeat(32), AquaController.CORE_MAX_CLIENT_NAME_BYTES)
    )
    equal(
        "129th byte truncates before a whole supplementary character", "😀".repeat(32),
        truncate("😀".repeat(33), AquaController.CORE_MAX_CLIENT_NAME_BYTES)
    )
    // The JNI UTF-16 -> UTF-8 conversion replaces an isolated surrogate with U+FFFD.
    equal(
        "isolated surrogate uses three-byte replacement budget", "\uD800",
        truncate("\uD800", 3)
    )
    equal(
        "isolated surrogate excluded below replacement budget", "",
        truncate("\uD800", 2)
    )

    val sanitized = PlaybackSettings(
        capacityMs = 110,
        startupTargetMs = 100,
        floorTargetMs = 95,
    ).sanitized()
    equal("capacity retained", 110, sanitized.capacityMs)
    equal("startup still normalized", 73, sanitized.startupTargetMs)
    equal("illegal floor retained for Core", 95, sanitized.floorTargetMs)
    equal(
        "negative floor retained for Core", -5,
        PlaybackSettings(floorTargetMs = -5).sanitized().floorTargetMs
    )
    equal(
        "floor above capacity retained for Core", 500,
        PlaybackSettings(capacityMs = 15, floorTargetMs = 500).sanitized().floorTargetMs
    )

    val exactDiag = LongArray(AquaStateDiag.COUNT).also { it[0] = AquaStateDiag.COUNT.toLong() }
    equal("diagnostic exact length accepted", true, AquaStateDiag.fromArray(exactDiag).isUsable)
    equal(
        "diagnostic short length rejected", false,
        AquaStateDiag.fromArray(exactDiag.copyOf(AquaStateDiag.COUNT - 1)).isUsable
    )
    equal(
        "diagnostic long length rejected", false,
        AquaStateDiag.fromArray(exactDiag.copyOf(AquaStateDiag.COUNT + 1)).isUsable
    )
    equal(
        "diagnostic wrong field count rejected", false,
        AquaStateDiag.fromArray(LongArray(AquaStateDiag.COUNT)).isUsable
    )

    equal(
        "active Wi-Fi holds lock", true,
        shouldHoldWifiLock(
            activeNetworkPresent = true, activeNetworkIsWifi = true,
            connectedWifiAvailable = false
        )
    )
    equal(
        "active cellular ignores connected Wi-Fi", false,
        shouldHoldWifiLock(
            activeNetworkPresent = true, activeNetworkIsWifi = false,
            connectedWifiAvailable = true
        )
    )
    equal(
        "active VPN ignores connected Wi-Fi", false,
        shouldHoldWifiLock(
            activeNetworkPresent = true, activeNetworkIsWifi = false,
            connectedWifiAvailable = true
        )
    )
    equal(
        "unknown active transport ignores connected Wi-Fi", false,
        shouldHoldWifiLock(
            activeNetworkPresent = true, activeNetworkIsWifi = false,
            connectedWifiAvailable = true
        )
    )
    equal(
        "no active network falls back to connected Wi-Fi", true,
        shouldHoldWifiLock(
            activeNetworkPresent = false, activeNetworkIsWifi = false,
            connectedWifiAvailable = true
        )
    )
    equal(
        "no active network and no Wi-Fi releases lock", false,
        shouldHoldWifiLock(
            activeNetworkPresent = false, activeNetworkIsWifi = false,
            connectedWifiAvailable = false
        )
    )

    // PlaybackWindowModel：容量/起步/target 下限的联动 coerce（与 core 约束同口径）。
    val narrowed = PlaybackWindowModel.updateCapacity(
        PlaybackSettings(capacityMs = 500, startupTargetMs = 300, floorTargetMs = 200), 60
    )
    equal("capacity coerced", 60, narrowed.capacityMs)
    equal("startup narrowed to 2/3 of capacity", 40, narrowed.startupTargetMs)
    equal("floor narrowed below T_max", 39, narrowed.floorTargetMs)
    val raised = PlaybackWindowModel.updateStartupTarget(PlaybackSettings(capacityMs = 100), 400)
    equal("startup raises capacity to 1.5x", 600, raised.capacityMs)
    equal("startup kept within 2/3 of raised capacity", 400, raised.startupTargetMs)
    val floored = PlaybackWindowModel.updateFloorTarget(PlaybackSettings(capacityMs = 50), 100)
    equal("floor raises capacity with headroom", 121, floored.capacityMs)
    equal("floor kept below T_max of raised capacity", 100, floored.floorTargetMs)
    equal(
        "floor zero clears without touching capacity", 0,
        PlaybackWindowModel.updateFloorTarget(
            PlaybackSettings(capacityMs = 50, floorTargetMs = 30),
            0
        ).floorTargetMs
    )
    equal(
        "preset apply overrides window values", 110,
        PlaybackWindowModel.applyPreset(
            PlaybackPreset.DEFAULT,
            PlaybackSettings(capacityMs = 15)
        ).capacityMs
    )

    // 重连退避阶梯：base 3s 翻倍、封顶 15s（与桌面 reconnect_backoff_seconds 同算法）。
    equal("backoff attempt 1 = base", 3000L, AquaController.reconnectBackoffMs(1))
    equal("backoff attempt 2 doubles", 6000L, AquaController.reconnectBackoffMs(2))
    equal("backoff attempt 3 doubles", 12000L, AquaController.reconnectBackoffMs(3))
    equal("backoff attempt 4 caps", 15000L, AquaController.reconnectBackoffMs(4))
    equal("backoff stays capped", 15000L, AquaController.reconnectBackoffMs(20))
    equal("log level clamps to Debug..Error", 2, normalizeLogLevel(0))
    equal("log level keeps valid", 4, normalizeLogLevel(4))

    // PollWatchers：切换结果 / 音频错误 epoch / 横幅 TTL / 日志环的纯状态机。
    val switchWatcher = SwitchOutcomeWatcher()
    equal(
        "first snapshot sets baseline without notice", null,
        switchWatcher.observe(7, AquaSwitchOutcome.SWITCHED, isRunning = true)
    )
    equal(
        "changed outcome while running notices", "播放设备已切换",
        switchWatcher.observe(8, AquaSwitchOutcome.SWITCHED, isRunning = true)
    )
    equal(
        "unchanged seq/outcome stays silent", null,
        switchWatcher.observe(8, AquaSwitchOutcome.SWITCHED, isRunning = true)
    )
    equal(
        "changed outcome while stopped stays silent", null,
        switchWatcher.observe(9, AquaSwitchOutcome.ROLLED_BACK, isRunning = false)
    )
    equal(
        "rolled back wording", "切换失败，已恢复原设备",
        switchWatcher.observe(10, AquaSwitchOutcome.ROLLED_BACK, isRunning = true)
    )
    switchWatcher.reset()
    equal(
        "reset clears baseline", null,
        switchWatcher.observe(10, AquaSwitchOutcome.ROLLED_BACK, isRunning = true)
    )

    val audioWatcher = AudioErrorWatcher()
    equal(
        "audio error raised on new epoch", AudioErrorWatcher.Event.Raised("设备不可用"),
        audioWatcher.observe(1, AquaAudioError.DEVICE_UNAVAILABLE)
    )
    equal(
        "same epoch repeats nothing",
        null,
        audioWatcher.observe(1, AquaAudioError.DEVICE_UNAVAILABLE)
    )
    equal(
        "recovery clears with previous text", AudioErrorWatcher.Event.Cleared("设备不可用"),
        audioWatcher.observe(2, AquaAudioError.NONE)
    )
    equal(
        "recovery without prior error is silent", null,
        AudioErrorWatcher().observe(1, AquaAudioError.NONE)
    )

    val notice = SwitchNoticeState(ttlMs = 5000)
    notice.show("横幅", 1000)
    equal("notice visible inside ttl", "横幅", notice.text)
    equal("notice not expired at ttl boundary", false, notice.expire(6000))
    equal("notice expired past ttl", true, notice.expire(6001))
    equal("notice cleared after expiry", null, notice.text)

    val ring = UiLogRing(capacity = 3)
    listOf("a", "b", "c", "d").forEach(ring::append)
    equal("log ring trims oldest", listOf("b", "c", "d"), ring.lines.toList())

    println("AndroidBoundaryChecks: $checks checks passed")
}

class AndroidBoundaryChecks {
    @Test
    fun boundaryRules() {
        main()
    }
}
