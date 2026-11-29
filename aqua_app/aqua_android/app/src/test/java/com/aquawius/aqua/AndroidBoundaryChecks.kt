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

    val truncate = AquaController.Companion::truncateJniUtf8
    equal("empty budget", "", truncate("abc", 0))
    equal("negative budget", "", truncate("abc", -1))
    equal("ascii exact", "abc", truncate("abc", 3))
    equal("ascii truncated", "ab", truncate("abc", 2))
    equal("NUL is one standard UTF-8 byte", "\u0000", truncate("\u0000", 1))
    equal("NUL plus supplementary boundary", "\u0000" + "😀".repeat(31),
        truncate("\u0000" + "😀".repeat(32), AquaController.CORE_MAX_CLIENT_NAME_BYTES))
    equal("two-byte boundary excluded", "", truncate("é", 1))
    equal("two-byte boundary included", "é", truncate("é", 2))
    equal("three-byte boundary excluded", "", truncate("中", 2))
    equal("three-byte boundary included", "中", truncate("中", 3))
    equal("four-byte boundary excluded", "", truncate("😀", 3))
    equal("four-byte boundary included", "😀", truncate("😀", 4))
    equal("plane 1 boundary included", String(Character.toChars(0x10000)),
        truncate(String(Character.toChars(0x10000)), 4))
    equal("unicode maximum included", String(Character.toChars(0x10FFFF)),
        truncate(String(Character.toChars(0x10FFFF)), 4))
    equal("mixed code points are not split", "Aé", truncate("Aé中😀", 5))
    equal("mixed exact BMP end", "Aé中", truncate("Aé中😀", 6))
    equal("supplementary does not fit one-byte remainder", "Aé中", truncate("Aé中😀", 7))
    equal("supplementary does not fit two-byte remainder", "Aé中", truncate("Aé中😀", 8))
    equal("supplementary does not fit three-byte remainder", "Aé中", truncate("Aé中😀", 9))
    equal("mixed exact supplementary end", "Aé中😀", truncate("Aé中😀", 10))
    equal("128-byte client name fits 32 supplementary characters", "😀".repeat(32),
        truncate("😀".repeat(32), AquaController.CORE_MAX_CLIENT_NAME_BYTES))
    equal("129th byte truncates before a whole supplementary character", "😀".repeat(32),
        truncate("😀".repeat(33), AquaController.CORE_MAX_CLIENT_NAME_BYTES))
    // The JNI UTF-16 -> UTF-8 conversion replaces an isolated surrogate with U+FFFD.
    equal("isolated surrogate uses three-byte replacement budget", "\uD800",
        truncate("\uD800", 3))
    equal("isolated surrogate excluded below replacement budget", "",
        truncate("\uD800", 2))

    val sanitized = PlaybackSettings(
        capacityMs = 110,
        startupTargetMs = 100,
        floorTargetMs = 95,
    ).sanitized()
    equal("capacity retained", 110, sanitized.capacityMs)
    equal("startup still normalized", 73, sanitized.startupTargetMs)
    equal("illegal floor retained for Core", 95, sanitized.floorTargetMs)
    equal("negative floor retained for Core", -5,
        PlaybackSettings(floorTargetMs = -5).sanitized().floorTargetMs)
    equal("floor above capacity retained for Core", 500,
        PlaybackSettings(capacityMs = 15, floorTargetMs = 500).sanitized().floorTargetMs)

    val exactDiag = LongArray(AquaStateDiag.COUNT).also { it[0] = AquaStateDiag.COUNT.toLong() }
    equal("diagnostic exact length accepted", true, AquaStateDiag.fromArray(exactDiag).isUsable)
    equal("diagnostic short length rejected", false,
        AquaStateDiag.fromArray(exactDiag.copyOf(AquaStateDiag.COUNT - 1)).isUsable)
    equal("diagnostic long length rejected", false,
        AquaStateDiag.fromArray(exactDiag.copyOf(AquaStateDiag.COUNT + 1)).isUsable)
    equal("diagnostic wrong field count rejected", false,
        AquaStateDiag.fromArray(LongArray(AquaStateDiag.COUNT)).isUsable)

    equal("active Wi-Fi holds lock", true,
        shouldHoldWifiLock(activeNetworkPresent = true, activeNetworkIsWifi = true,
            connectedWifiAvailable = false))
    equal("active cellular ignores connected Wi-Fi", false,
        shouldHoldWifiLock(activeNetworkPresent = true, activeNetworkIsWifi = false,
            connectedWifiAvailable = true))
    equal("active VPN ignores connected Wi-Fi", false,
        shouldHoldWifiLock(activeNetworkPresent = true, activeNetworkIsWifi = false,
            connectedWifiAvailable = true))
    equal("unknown active transport ignores connected Wi-Fi", false,
        shouldHoldWifiLock(activeNetworkPresent = true, activeNetworkIsWifi = false,
            connectedWifiAvailable = true))
    equal("no active network falls back to connected Wi-Fi", true,
        shouldHoldWifiLock(activeNetworkPresent = false, activeNetworkIsWifi = false,
            connectedWifiAvailable = true))
    equal("no active network and no Wi-Fi releases lock", false,
        shouldHoldWifiLock(activeNetworkPresent = false, activeNetworkIsWifi = false,
            connectedWifiAvailable = false))

    println("AndroidBoundaryChecks: $checks checks passed")
}

class AndroidBoundaryChecks {
    @Test
    fun boundaryRules() {
        main()
    }
}
