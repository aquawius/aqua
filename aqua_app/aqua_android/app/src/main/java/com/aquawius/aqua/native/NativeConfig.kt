package com.aquawius.aqua.native

import com.aquawius.aqua.PlaybackSettings
import com.aquawius.aqua.StreamSettings

/**
 * 创建 native 句柄的完整配置（Dart/Java 侧不需要字符串拼接设备 id）。
 *
 * 数值字段通过 [toPayload] 打成 DoubleArray；布局与
 * `aqua_core/src/c_api/aqua_capi_jni_config.h` 的 `ConfigPayloadIndex` 一致。
 * Kotlin `Index` / `toPayload` 是手工镜像，不在 host `aqua_capi_test` 执行范围内；
 * 该测试只覆盖 C 侧 `parse_config_payload` / `build_runtime_config`。改字段必须同步
 * Kotlin、C 头与 JNI；Kotlin 侧目前无自动测试，运行期装配由真机 smoke 验证。
 */
data class AquaNativeConfig(
    val serverIp: String,
    val serverPort: Int = 50051,
    val clientName: String = "aqua_android",
    val udpPortOverride: Int = 0,
    val logLevel: Int = -1,
    val stream: StreamSettings = StreamSettings(),
    val playback: PlaybackSettings = PlaybackSettings(),
    val deviceBufferFrames: Int = 0,
    /** -1 = 跟随系统；>= 0 = Android AudioDeviceInfo.id。 */
    val initialDeviceId: Int = -1,
    val lowLatency: Boolean = true,
    val preferCurrent: Boolean = false,
) {
    fun toPayload(): DoubleArray {
        val values = DoubleArray(SIZE)
        values[Index.SERVER_PORT] = serverPort.toDouble()
        values[Index.UDP_PORT_OVERRIDE] = udpPortOverride.toDouble()
        values[Index.LOG_LEVEL] = logLevel.toDouble()
        values[Index.REQUEST_CODEC] = stream.codec.code.toDouble()
        values[Index.REQUEST_PACKET_MS] = stream.packet.ms
        values[Index.REQUEST_OPUS_KBPS] = stream.opusKbps.toDouble()
        values[Index.CAPACITY_MS] = playback.capacityMs.toDouble()
        values[Index.STARTUP_TARGET_MS] = playback.startupTargetMs.toDouble()
        values[Index.FIXED_TARGET_MS] = 0.0 // App 不暴露固定 target（0 = 自适应）
        values[Index.FLOOR_TARGET_MS] = playback.floorTargetMs.toDouble()
        values[Index.STALL_PEAK_CAP_MS] = playback.stallPeakCapMs.toDouble()
        values[Index.STALL_PEAK_DECAY_MS_PER_SEC] = playback.stallPeakDecayMsPerSec
        values[Index.STALL_THRESHOLD_MS] = playback.stallThresholdMs.toDouble()
        values[Index.STALL_EVENT_EVAL_THRESHOLD_MS] = playback.stallEventEvalThresholdMs.toDouble()
        values[Index.STALL_EVENT_EVAL_INTERVAL_MS] = playback.stallEventEvalIntervalMs.toDouble()
        values[Index.DEVICE_BUFFER_FRAMES] = deviceBufferFrames.toDouble()
        values[Index.DEVICE_ID] = initialDeviceId.toDouble()
        values[Index.LOW_LATENCY] = if (lowLatency) 1.0 else 0.0
        values[Index.PREFER_CURRENT] = if (preferCurrent) 1.0 else 0.0
        values[Index.CONCEALMENT] = if (playback.concealment) 1.0 else 0.0
        values[Index.SPLICE] = if (playback.splice) 1.0 else 0.0
        values[Index.RATE_CONTROL] = if (playback.rateControl) 1.0 else 0.0
        return values
    }

    private object Index {
        const val SERVER_PORT = 0
        const val UDP_PORT_OVERRIDE = 1
        const val LOG_LEVEL = 2
        const val REQUEST_CODEC = 3
        const val REQUEST_PACKET_MS = 4
        const val REQUEST_OPUS_KBPS = 5
        const val CAPACITY_MS = 6
        const val STARTUP_TARGET_MS = 7
        const val FIXED_TARGET_MS = 8
        const val FLOOR_TARGET_MS = 9
        const val STALL_PEAK_CAP_MS = 10
        const val STALL_PEAK_DECAY_MS_PER_SEC = 11
        const val STALL_THRESHOLD_MS = 12
        const val STALL_EVENT_EVAL_THRESHOLD_MS = 13
        const val STALL_EVENT_EVAL_INTERVAL_MS = 14
        const val DEVICE_BUFFER_FRAMES = 15
        const val DEVICE_ID = 16
        const val LOW_LATENCY = 17
        const val PREFER_CURRENT = 18
        const val CONCEALMENT = 19
        const val SPLICE = 20
        const val RATE_CONTROL = 21
    }

    companion object {
        /** 与 C 头 `kConfigPayloadSize` 一致。 */
        const val SIZE = 22
    }
}
