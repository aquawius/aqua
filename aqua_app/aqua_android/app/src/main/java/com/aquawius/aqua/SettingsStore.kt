package com.aquawius.aqua

import android.content.SharedPreferences
import kotlin.math.roundToInt

/**
 * 应用偏好的读写（单一 schema）。
 *
 * 只接受 `config_version=1`；缺失或版本不匹配时全部使用默认值，不迁移旧键。
 * 读取全部走容错类型转换，手改坏类型不会让 App 启动崩溃。
 */
object SettingsStore {
    const val PREFS_NAME = "aqua"
    const val CONFIG_VERSION = 1
    const val KEY_CONFIG_VERSION = "config_version"

    const val KEY_SERVER_IP = "server_ip"
    const val KEY_SERVER_PORT = "server_port"
    const val KEY_CLIENT_NAME = "client_name"
    const val KEY_UDP_PORT_OVERRIDE = "udp_port_override"
    const val KEY_LOG_LEVEL = "log_level"

    const val KEY_CODEC = "stream_codec"
    const val KEY_PACKET = "stream_packet"
    const val KEY_OPUS_KBPS = "stream_opus_kbps"

    const val KEY_CAPACITY_MS = "playout_capacity_ms"
    const val KEY_STARTUP_TARGET_MS = "playout_startup_target_ms"
    const val KEY_FLOOR_TARGET_MS = "playout_floor_target_ms"
    const val KEY_STALL_CAP_MS = "playout_stall_cap_ms"
    const val KEY_STALL_DECAY_MS_PER_SEC = "playout_stall_decay_ms_per_sec"
    const val KEY_STALL_THRESHOLD_MS = "playout_stall_threshold_ms"
    const val KEY_EVENT_EVAL_THRESHOLD_MS = "playout_event_eval_threshold_ms"
    const val KEY_EVENT_EVAL_INTERVAL_MS = "playout_event_eval_interval_ms"
    const val KEY_CONCEALMENT = "playout_concealment"
    const val KEY_SPLICE = "playout_splice"
    const val KEY_RATE_CONTROL = "playout_rate_control"
    const val KEY_PRESET = "playout_preset"
    const val KEY_CUSTOM = "playout_custom"

    const val KEY_AUTO_RECONNECT = "auto_reconnect"
    const val KEY_KEEP_SCREEN_ON = "keep_screen_on"
    const val KEY_ALLOW_SIMULTANEOUS = "allow_simultaneous_playback"
    const val KEY_LOW_LATENCY = "playback_low_latency"

    const val KEY_THEME_STYLE = "theme_style"
    const val KEY_THEME_MODE = "theme_mode"

    const val DEFAULT_SERVER_IP = "192.168.1.100"
    const val DEFAULT_SERVER_PORT = "50051"

    data class Stored(
        val serverIp: String,
        val serverPort: String,
        val clientName: String,
        val udpPortOverride: String,
        val logLevel: Int,
        val stream: StreamSettings,
        val playback: PlaybackSettings,
        val preset: PlaybackPreset,
        val custom: Boolean,
        val autoReconnect: Boolean,
        val keepScreenOn: Boolean,
        val allowSimultaneousPlayback: Boolean,
        val lowLatency: Boolean,
        val configVersionCurrent: Boolean,
    )

    private fun defaults(defaultClientName: String) = Stored(
        serverIp = DEFAULT_SERVER_IP,
        serverPort = DEFAULT_SERVER_PORT,
        clientName = truncateJniUtf8(
            defaultClientName,
            AquaController.CORE_MAX_CLIENT_NAME_BYTES,
        ),
        udpPortOverride = "",
        logLevel = 2, // Info
        stream = StreamSettings(),
        playback = PlaybackPreset.DEFAULT.applyTo(PlaybackSettings()),
        preset = PlaybackPreset.DEFAULT,
        custom = false,
        autoReconnect = false,
        keepScreenOn = false,
        allowSimultaneousPlayback = false,
        lowLatency = true,
        configVersionCurrent = false,
    )

    fun load(prefs: SharedPreferences, defaultClientName: String): Stored {
        // 容错读取：类型不符 / 手改坏值返回 fallback，而不是抛 ClassCastException。
        val all = prefs.all
        if ((all[KEY_CONFIG_VERSION] as? Int) != CONFIG_VERSION) {
            // 版本不符时连同旧主题等旁路键一起清除，并立即建立 v1，避免旧键复活或
            // 首次连接前选择的主题在重启后丢失。
            prefs.edit().clear().putInt(KEY_CONFIG_VERSION, CONFIG_VERSION).commit()
            return defaults(defaultClientName)
        }
        fun raw(key: String): Any? = all[key]

        fun text(key: String, fallback: String): String =
            (raw(key) as? String) ?: fallback

        fun number(key: String, fallback: Int): Int {
            val value = raw(key) ?: return fallback
            return when (value) {
                is Int -> value
                is Long -> value.toInt()
                is Float -> value.roundToInt()
                is Double -> value.roundToInt()
                is String -> value.toIntOrNull() ?: fallback
                else -> fallback
            }
        }

        fun flag(key: String, fallback: Boolean): Boolean {
            val value = raw(key) ?: return fallback
            return when (value) {
                is Boolean -> value
                is String -> value.toBooleanStrictOrNull() ?: fallback
                else -> fallback
            }
        }

        fun real(key: String, fallback: Double): Double {
            val value = raw(key) ?: return fallback
            return when (value) {
                is Float -> value.toDouble()
                is Double -> value
                is Int -> value.toDouble()
                is Long -> value.toDouble()
                is String -> value.toDoubleOrNull() ?: fallback
                else -> fallback
            }
        }

        val preset = PlaybackPreset.fromId(
            text(KEY_PRESET, "").takeIf { it.isNotEmpty() },
        )
        val custom = flag(KEY_CUSTOM, false)
        val concealment = flag(KEY_CONCEALMENT, true)
        val splice = flag(KEY_SPLICE, true)
        val rateControl = flag(KEY_RATE_CONTROL, true)
        // 非自定义模式：预设是权威；三个开关独立于预设，始终按持久化值恢复。
        val playback = if (custom) {
            PlaybackSettings(
                capacityMs = number(KEY_CAPACITY_MS, PlaybackPreset.DEFAULT.capacityMs),
                startupTargetMs = number(
                    KEY_STARTUP_TARGET_MS,
                    PlaybackPreset.DEFAULT.startupTargetMs,
                ),
                floorTargetMs = number(KEY_FLOOR_TARGET_MS, 0),
                stallPeakCapMs = number(KEY_STALL_CAP_MS, PlaybackPreset.DEFAULT.stallPeakCapMs),
                stallPeakDecayMsPerSec = real(
                    KEY_STALL_DECAY_MS_PER_SEC,
                    PlaybackPreset.DEFAULT.stallPeakDecayMsPerSec,
                ),
                stallThresholdMs = number(KEY_STALL_THRESHOLD_MS, -1),
                stallEventEvalThresholdMs = number(KEY_EVENT_EVAL_THRESHOLD_MS, 30),
                stallEventEvalIntervalMs = number(KEY_EVENT_EVAL_INTERVAL_MS, 1000),
                concealment = concealment,
                splice = splice,
                rateControl = rateControl,
            )
        } else {
            preset.applyTo(
                PlaybackSettings(
                    concealment = concealment,
                    splice = splice,
                    rateControl = rateControl,
                ),
            )
        }

        val codec = CodecPreference.fromId(text(KEY_CODEC, "").takeIf { it.isNotEmpty() })
        var packet = PacketPreference.fromId(text(KEY_PACKET, "").takeIf { it.isNotEmpty() })
        if (codec != CodecPreference.PCM && packet == PacketPreference.MS_2) {
            // 2 ms 只在显式 PCM 下安全；AUTO 也可能协商到 Opus。
            packet = PacketPreference.AUTO
        }
        val storedOpus = number(KEY_OPUS_KBPS, 0)
        val opusKbps = if (storedOpus in StreamSettings.OPUS_BITRATES) storedOpus else 0
        val storedLogLevel = number(KEY_LOG_LEVEL, -1)

        return Stored(
            serverIp = text(KEY_SERVER_IP, DEFAULT_SERVER_IP)
                .ifBlank { DEFAULT_SERVER_IP },
            serverPort = text(KEY_SERVER_PORT, DEFAULT_SERVER_PORT).ifBlank { DEFAULT_SERVER_PORT },
            clientName = truncateJniUtf8(
                text(KEY_CLIENT_NAME, defaultClientName)
                    .ifBlank { defaultClientName },
                AquaController.CORE_MAX_CLIENT_NAME_BYTES,
            ),
            udpPortOverride = text(KEY_UDP_PORT_OVERRIDE, ""),
            // 旧档位（-1 默认 / 0 Trace / 5 Fatal）映射到 Info：档位集已收敛为
            // 与桌面一致的 Debug/Info/Warn/Error。
            logLevel = normalizeLogLevel(storedLogLevel),
            stream = StreamSettings(codec = codec, packet = packet, opusKbps = opusKbps),
            playback = playback,
            preset = preset,
            custom = custom,
            autoReconnect = flag(KEY_AUTO_RECONNECT, false),
            keepScreenOn = flag(KEY_KEEP_SCREEN_ON, false),
            allowSimultaneousPlayback = flag(KEY_ALLOW_SIMULTANEOUS, false),
            lowLatency = flag(KEY_LOW_LATENCY, true),
            configVersionCurrent = true,
        )
    }

    /** 把当前控制器状态写进调用方已有的 editor（与其它偏好同一个事务落盘）。 */
    fun write(
        editor: SharedPreferences.Editor,
        controller: AquaController
    ): SharedPreferences.Editor {
        val playback = controller.playback
        val stream = controller.stream
        return editor
            .putInt(KEY_CONFIG_VERSION, CONFIG_VERSION)
            .putString(KEY_SERVER_IP, controller.serverIp.trim())
            .putString(KEY_SERVER_PORT, controller.serverPort.trim())
            .putString(KEY_CLIENT_NAME, controller.clientName.trim())
            .putString(KEY_UDP_PORT_OVERRIDE, controller.udpPortOverride.trim())
            .putInt(KEY_LOG_LEVEL, controller.logLevel)
            .putString(KEY_CODEC, stream.codec.name)
            .putString(KEY_PACKET, stream.packet.name)
            .putInt(KEY_OPUS_KBPS, stream.opusKbps)
            .putInt(KEY_CAPACITY_MS, playback.capacityMs)
            .putInt(KEY_STARTUP_TARGET_MS, playback.startupTargetMs)
            .putInt(KEY_FLOOR_TARGET_MS, playback.floorTargetMs)
            .putInt(KEY_STALL_CAP_MS, playback.stallPeakCapMs)
            .putFloat(KEY_STALL_DECAY_MS_PER_SEC, playback.stallPeakDecayMsPerSec.toFloat())
            .putInt(KEY_STALL_THRESHOLD_MS, playback.stallThresholdMs)
            .putInt(KEY_EVENT_EVAL_THRESHOLD_MS, playback.stallEventEvalThresholdMs)
            .putInt(KEY_EVENT_EVAL_INTERVAL_MS, playback.stallEventEvalIntervalMs)
            .putBoolean(KEY_CONCEALMENT, playback.concealment)
            .putBoolean(KEY_SPLICE, playback.splice)
            .putBoolean(KEY_RATE_CONTROL, playback.rateControl)
            .putString(KEY_PRESET, controller.playbackPreset.name)
            .putBoolean(KEY_CUSTOM, controller.playbackCustom)
            .putBoolean(KEY_AUTO_RECONNECT, controller.autoReconnect)
            .putBoolean(KEY_KEEP_SCREEN_ON, controller.keepScreenOn)
            .putBoolean(KEY_ALLOW_SIMULTANEOUS, controller.allowSimultaneousPlayback)
            .putBoolean(KEY_LOW_LATENCY, controller.playbackLowLatency)
    }
}
