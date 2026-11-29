package com.aquawius.aqua.ui

import com.aquawius.aqua.AquaCounter
import com.aquawius.aqua.AquaRates
import java.util.Locale

internal fun formatDuration(ms: Long): String {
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

internal fun Long.f0(): String = String.format(Locale.US, "%d", this)

internal fun Int.f0(): String = this.toString()

internal fun Long.nsToMs(): String = String.format(Locale.US, "%.3f ms", this / 1_000_000.0)

internal fun Long.fBytes(): String = when {
    this >= 1L shl 30 -> String.format(Locale.US, "%.2f GB", this / (1L shl 30).toDouble())
    this >= 1L shl 20 -> String.format(Locale.US, "%.2f MB", this / (1L shl 20).toDouble())
    this >= 1L shl 10 -> String.format(Locale.US, "%.1f KB", this / (1L shl 10).toDouble())
    else -> String.format(Locale.US, "%d B", this)
}

internal fun Double.f0(): String = String.format(Locale.US, "%.0f", this)
internal fun Double.formatOneDecimal(): String = String.format(Locale.US, "%.1f", this)
internal fun Double.f2(): String = String.format(Locale.US, "%.2f", this)
internal fun Double.f3(): String = String.format(Locale.US, "%.3f", this)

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

internal fun AquaRates?.count(counter: AquaCounter): String? = this?.get(counter)?.fRate()

internal fun AquaRates?.counts(vararg counters: AquaCounter): String? {
    if (this == null) return null
    val parts = counters.map { c -> this[c]?.fRate() }
    if (parts.all { it == null }) return null
    return parts.joinToString(" · ") { it ?: "—" }
}

internal fun AquaRates?.bytes(counter: AquaCounter): String? = this?.get(counter)?.fBytesRate()

internal fun AquaRates?.ms(counter: AquaCounter, packetMs: Double): String? =
    this?.get(counter)?.let { "${(it * packetMs).formatOneDecimal()} ms/s" }
