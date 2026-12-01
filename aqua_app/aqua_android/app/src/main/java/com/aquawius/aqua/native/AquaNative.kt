package com.aquawius.aqua.native

/**
 * JNI 薄桥：与 aqua_core C API (aqua_capi.h) 动态注册的 native 方法一一对应。
 *
 * 轮询模型（没有 native → Kotlin 回调）：Controller 周期拉取 state / 快照 /
 * connectResult。所有方法都由 [com.aquawius.aqua.AquaClient] 串行调用。
 *
 * 快照约定：每个分组返回 LongArray(field_count)，`raw[0]` = 本组字段数；
 * 时间量（ms）用微秒上线（×1000），比值 ×1e6，`drift_ppm` 用毫 ppm（×1000）。
 * 分组定义与单位见 `native/DiagGroups.kt` 与 C 头。
 */
object AquaNative {
    init {
        System.loadLibrary("aqua")
    }

    // ---- 生命周期 ----

    /** 创建句柄：数值负载布局见 [NativeConfig]；deviceId 由 native 编码成 "android:N"。 */
    external fun nativeCreate(serverIp: String, clientName: String, payload: DoubleArray): Long

    external fun nativeStart(handle: Long): Int
    external fun nativeStop(handle: Long): Int
    external fun nativeDestroy(handle: Long)

    // ---- 查询 ----

    external fun nativeGetState(handle: Long): Int
    external fun nativeGetLastAudioError(handle: Long): Int
    external fun nativeGetAudioErrorEpoch(handle: Long): Long

    /** 最近一次 start 失败的可读原因；未失败为空串。 */
    external fun nativeGetLastError(handle: Long): String?

    external fun nativeGetVersion(): String?

    /** 进程级日志级别，立即生效（对应 C API aqua_set_log_level）。 */
    external fun nativeSetLogLevel(level: Int)

    /** 构建时的 Git commit hash（全局，无需句柄）；JNI OOM 时可能为 null。 */
    external fun nativeGetGitHash(): String?

    /**
     * 连接结果 LongArray(12)：
     * `[sessionId, advertisedPort, encoding, channels, sampleRate, frameCount,
     * codec, streamId, ssrc, packetUs, opusKbps, learnedPort]`；未连接时返回 null。
     */
    external fun nativeGetConnectResult(handle: Long): LongArray?

    /** `[advertisedAddress, learnedAddress]`；未连接时返回 null，未学到为空串。 */
    external fun nativeGetUdpAddresses(handle: Long): Array<String?>?

    // ---- 模块化诊断 ----

    external fun nativeGetStateDiag(handle: Long): LongArray?
    external fun nativeGetStreamDiag(handle: Long): LongArray?
    external fun nativeGetNetDiag(handle: Long): LongArray?
    external fun nativeGetPlayoutDiag(handle: Long): LongArray?
    external fun nativeGetLedgerDiag(handle: Long): LongArray?

    // ---- 播放设备 ----

    /** 设备 id 字符串：[requested, stream]（"android:N"；空串 = 无/未知）。 */
    external fun nativeGetDeviceIds(handle: Long): Array<String?>?

    /** -1 = 跟随系统；其他值由 native 编码成 "android:N"。 */
    external fun nativeSetPlaybackDevice(handle: Long, deviceId: Int): Int

    external fun nativeNotifyDevicesChanged(handle: Long, deviceIds: IntArray)
}
