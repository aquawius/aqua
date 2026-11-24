package com.aquawius.aqua

import android.content.SharedPreferences

/**
 * 应用偏好的读写（单一 schema，不做旧版本迁移）。
 *
 * 旧版的槽位键（`jb_*`）与 `config_version` 已随 C API 代际切换删除：本客户端的
 * 配置现在全部是毫秒口径，旧文件里的孤立键不会被读取，也不影响首次启动。
 */
object SettingsStore {
    const val PREFS_NAME = "aqua"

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
    const val KEY_FIXED_TARGET_MS = "playout_fixed_target_ms"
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
    )

    fun load(prefs: SharedPreferences, defaultClientName: String): Stored {
        // 只回退连接身份/应用设置这类“语义没变、键名改了”的旧键；
        // 旧版播放窗口的槽/包周期键（jb_*）属于被删除的口径，不迁移。
        fun string(legacy: String, key: String, fallback: String): String =
            prefs.getString(key, null) ?: prefs.getString(legacy, null) ?: fallback

        fun int(legacy: String, key: String, fallback: Int): Int =
            if (prefs.contains(key)) prefs.getInt(key, fallback) else prefs.getInt(legacy, fallback)

        fun bool(legacy: String, key: String, fallback: Boolean): Boolean =
            if (prefs.contains(key)) prefs.getBoolean(key, fallback) else prefs.getBoolean(legacy, fallback)

        val preset = PlaybackPreset.fromId(prefs.getString(KEY_PRESET, null))
        val custom = prefs.getBoolean(KEY_CUSTOM, false)
        val concealment = prefs.getBoolean(KEY_CONCEALMENT, true)
        val splice = prefs.getBoolean(KEY_SPLICE, true)
        val rateControl = prefs.getBoolean(KEY_RATE_CONTROL, true)
        // 非自定义模式：预设是权威（旧文件里残留的自定义数值不会污染界面）；
        // 三个开关独立于预设，始终按持久化值恢复。
        val playback = if (custom) {
            PlaybackSettings(
                capacityMs = prefs.getInt(KEY_CAPACITY_MS, PlaybackPreset.DEFAULT.capacityMs),
                startupTargetMs = prefs.getInt(
                    KEY_STARTUP_TARGET_MS,
                    PlaybackPreset.DEFAULT.startupTargetMs,
                ),
                fixedTargetMs = prefs.getInt(KEY_FIXED_TARGET_MS, 0),
                floorTargetMs = prefs.getInt(KEY_FLOOR_TARGET_MS, 0),
                stallPeakCapMs = prefs.getInt(
                    KEY_STALL_CAP_MS,
                    PlaybackPreset.DEFAULT.stallPeakCapMs,
                ),
                stallPeakDecayMsPerSec = prefs.getFloat(
                    KEY_STALL_DECAY_MS_PER_SEC,
                    PlaybackPreset.DEFAULT.stallPeakDecayMsPerSec.toFloat(),
                ).toDouble(),
                stallThresholdMs = prefs.getInt(KEY_STALL_THRESHOLD_MS, -1),
                stallEventEvalThresholdMs = prefs.getInt(KEY_EVENT_EVAL_THRESHOLD_MS, 30),
                stallEventEvalIntervalMs = prefs.getInt(KEY_EVENT_EVAL_INTERVAL_MS, 1000),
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
        return Stored(
            serverIp = string("rpc_ip", KEY_SERVER_IP, DEFAULT_SERVER_IP),
            serverPort = prefs.getString(KEY_SERVER_PORT, null) ?: DEFAULT_SERVER_PORT,
            clientName = string("client_name", KEY_CLIENT_NAME, defaultClientName),
            udpPortOverride = string("udp_force_port", KEY_UDP_PORT_OVERRIDE, ""),
            logLevel = int("log_level", KEY_LOG_LEVEL, -1),
            stream = StreamSettings(
                codec = CodecPreference.fromId(prefs.getString(KEY_CODEC, null)),
                packet = PacketPreference.fromId(prefs.getString(KEY_PACKET, null)),
                opusKbps = prefs.getInt(KEY_OPUS_KBPS, 0),
            ),
            playback = playback,
            preset = preset,
            custom = custom,
            autoReconnect = bool("auto_reconnect", KEY_AUTO_RECONNECT, false),
            keepScreenOn = bool("keep_screen_on", KEY_KEEP_SCREEN_ON, false),
            allowSimultaneousPlayback = bool(
                "allow_simultaneous_playback",
                KEY_ALLOW_SIMULTANEOUS,
                false,
            ),
            lowLatency = bool("playback_low_latency", KEY_LOW_LATENCY, true),
        )
    }

    /** 把当前控制器状态写进调用方已有的 editor（与其它偏好同一个事务落盘）。 */
    fun write(editor: SharedPreferences.Editor, controller: AquaController): SharedPreferences.Editor {
        val playback = controller.playback
        val stream = controller.stream
        return editor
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
            .putInt(KEY_FIXED_TARGET_MS, playback.fixedTargetMs)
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
