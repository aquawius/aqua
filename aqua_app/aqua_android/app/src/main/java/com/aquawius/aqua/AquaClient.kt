package com.aquawius.aqua

import com.aquawius.aqua.native.AquaLedgerDiag
import com.aquawius.aqua.native.AquaNative
import com.aquawius.aqua.native.AquaNativeConfig
import com.aquawius.aqua.native.AquaNetDiag
import com.aquawius.aqua.native.AquaPlayoutDiag
import com.aquawius.aqua.native.AquaStateDiag
import com.aquawius.aqua.native.AquaStreamDiag

/**
 * 客户端运行状态，对应 C 侧 RuntimeState（aqua_runtime_state 枚举镜像）。
 * 数值与 core 枚举声明顺序一一对应，禁止改动。
 */
enum class AquaRuntimeState(val code: Int, val label: String) {
    CREATED(0, "未连接"),
    STARTING(1, "连接中"),
    RUNNING(2, "播放中"),
    DEGRADED(3, "已降级"),
    STOPPING(4, "停止中"),
    STOPPED(5, "已停止"),
    ;

    companion object {
        fun fromCode(code: Int): AquaRuntimeState =
            entries.firstOrNull { it.code == code } ?: CREATED
    }
}

/** 本地播放状态，对应 C 侧 PlaybackState（aqua_playback_state 枚举镜像）。 */
enum class AquaPlaybackState(val code: Int, val label: String) {
    INACTIVE(0, "未激活"),
    STARTING(1, "启动中"),
    RUNNING(2, "运行中"),
    SWITCHING(3, "切换中"),
    FATAL(4, "致命错误"),
    ;

    companion object {
        fun fromCode(code: Int): AquaPlaybackState =
            entries.firstOrNull { it.code == code } ?: INACTIVE
    }
}

/** 播放路由的意图归属（aqua_route_mode 枚举镜像）。 */
enum class AquaRouteMode(val code: Int, val label: String) {
    FOLLOW_SYSTEM(0, "跟随系统"),
    PREFER_CURRENT(1, "优先当前设备"),
    PREFERRED_DEVICE(2, "指定设备"),
    ;

    companion object {
        fun fromCode(code: Int): AquaRouteMode =
            entries.firstOrNull { it.code == code } ?: FOLLOW_SYSTEM
    }
}

/** 切换事务结果（aqua_switch_outcome 枚举镜像）。 */
enum class AquaSwitchOutcome(val code: Int, val label: String) {
    NONE(0, "未切换"),
    SWITCHED(1, "已切换"),
    ROLLED_BACK(2, "已恢复原设备"),
    FELL_BACK_TO_SYSTEM(3, "已回退系统输出"),
    FATAL(4, "切换失败"),
    RETRY_PENDING(5, "切换重试中"),
    ;

    companion object {
        fun fromCode(code: Int): AquaSwitchOutcome =
            entries.firstOrNull { it.code == code } ?: NONE
    }
}

/** 运行期音频错误（aqua_audio_error 枚举镜像）。 */
enum class AquaAudioError(val code: Int, val label: String) {
    NONE(0, "无"),
    DEVICE_NOT_FOUND(1, "设备不存在"),
    DEVICE_UNAVAILABLE(2, "设备不可用"),
    DEVICE_DISCONNECTED(3, "设备已断开"),
    FORMAT_UNSUPPORTED(4, "格式不支持"),
    NOT_SUPPORTED(5, "不支持的操作"),
    PERMISSION_DENIED(6, "权限被拒"),
    ALREADY_RUNNING(7, "已在运行"),
    NOT_RUNNING(8, "未在运行"),
    INVALID_ARGUMENT(9, "参数无效"),
    BACKEND_FAILED(10, "后端失败"),
    ;

    companion object {
        fun fromCode(code: Int): AquaAudioError =
            entries.firstOrNull { it.code == code } ?: NONE
    }
}

/** PCM 编码（与 core AudioEncoding 同数值）。 */
enum class AquaEncoding(val code: Int, val label: String, val bitsPerSample: Int) {
    INVALID(0, "未知", 0),
    PCM_S16LE(1, "PCM S16LE", 16),
    PCM_S32LE(2, "PCM S32LE", 32),
    PCM_F32LE(3, "PCM F32LE", 32),
    PCM_S24LE(4, "PCM S24LE", 24),
    PCM_U8(5, "PCM U8", 8),
    ;

    companion object {
        fun fromCode(code: Int): AquaEncoding =
            entries.firstOrNull { it.code == code } ?: INVALID
    }
}

/** 协商后的流 codec（aqua_codec 的 PCM/OPUS 两档）。 */
enum class AquaCodec(val code: Int, val label: String) {
    PCM(0, "PCM"),
    OPUS(1, "Opus"),
    ;

    companion object {
        fun fromCode(code: Int): AquaCodec =
            entries.firstOrNull { it.code == code } ?: PCM
    }
}

/** host:port 格式化：IPv6 字面量加方括号，IPv4 不加；已带方括号则原样。 */
fun formatHostPort(host: String, port: Int): String =
    if (host.contains(':') && !host.startsWith('[')) "[$host]:$port" else "$host:$port"

/** 连接结果（协商后的会话契约 + 数据面 endpoint）。 */
data class AquaConnectResult(
    val sessionId: Long,
    val advertisedUdpAddress: String,
    val advertisedUdpPort: Int,
    val learnedUdpAddress: String,
    val learnedUdpPort: Int,
    val encoding: AquaEncoding,
    val codec: AquaCodec,
    val channels: Int,
    val sampleRate: Int,
    val frameCount: Int,
    val streamId: Long,
    val ssrc: Long,
    /** 一包的毫秒数（协商后的打包时长）。 */
    val packetMs: Double,
    /** 协商后的 Opus 码率；PCM 为 0。 */
    val opusKbps: Int,
) {
    /** 实际码率：Opus 用服务端回传值；PCM 按采样率 × 声道 × 位深计算。 */
    val bitrateKbps: Int
        get() = if (codec == AquaCodec.OPUS) {
            opusKbps
        } else if (encoding.bitsPerSample > 0) {
            sampleRate * channels * encoding.bitsPerSample / 1000
        } else {
            0
        }

    /** 当前实际对端（学到后优先）。 */
    val activeUdpAddress: String
        get() = learnedUdpAddress.ifEmpty { advertisedUdpAddress }

    val activeUdpPort: Int
        get() = if (learnedUdpAddress.isNotEmpty()) learnedUdpPort else advertisedUdpPort
}

/**
 * 回放客户端封装：薄包装 AquaNative，匹配一创建一使用的原生句柄。
 *
 * 生命周期（一次性）：create → start → stop → destroy；重连 = destroy 后重新
 * create（由 Controller 驱动）。create/start/stop/destroy 与所有查询都由
 * Controller 的单线程 executor 串行调用。
 */
class AquaClient(private val config: AquaNativeConfig) {
    private var handle: Long = 0
    private var createError: String = ""

    /** start 失败并销毁句柄后保留的终态，供 Controller 判断是否可以自动重连。 */
    private var retainedTerminalState: AquaRuntimeState? = null

    /** 创建并启动。返回 0 = AQUA_OK；失败时句柄已释放，只能重建。 */
    fun connect(): Int {
        destroy()
        // 新一次 create 开始后不再继承上一轮的失败终态；只有本次 start 失败
        // 才会重新保留 STOPPED。create 本身失败仍应报告合成 CREATED。
        retainedTerminalState = null
        createError = ""
        handle = AquaNative.nativeCreate(config.serverIp, config.clientName, config.toPayload())
        if (handle == 0L) {
            createError = "原生客户端创建失败（连接参数、播放参数或系统资源问题，详见 logcat tag aqua）"
            return STATUS_CREATE_FAILED
        }
        val rc = AquaNative.nativeStart(handle)
        if (rc != STATUS_OK) {
            createError = AquaNative.nativeGetLastError(handle).orEmpty()
            // 先保留 native 的真实终态，再销毁句柄；否则 state() 会退化成
            // 合成 CREATED，Controller 将错误地禁止网络/设备失败后的自动重连。
            retainedTerminalState = state().takeIf { it == AquaRuntimeState.STOPPED }
            destroy()
        }
        return rc
    }

    /** start 失败原因（含 create 被拒 / 控制面连接失败 / 配置校验失败）。 */
    fun lastError(): String =
        if (handle == 0L) createError else AquaNative.nativeGetLastError(handle).orEmpty()

    fun stop() {
        if (handle != 0L) {
            AquaNative.nativeStop(handle)
        }
    }

    fun destroy() {
        if (handle != 0L) {
            AquaNative.nativeDestroy(handle)
            handle = 0
        }
    }

    fun state(): AquaRuntimeState =
        if (handle == 0L) retainedTerminalState ?: AquaRuntimeState.CREATED
        else AquaRuntimeState.fromCode(AquaNative.nativeGetState(handle))

    fun lastAudioError(): AquaAudioError =
        if (handle == 0L) AquaAudioError.NONE
        else AquaAudioError.fromCode(AquaNative.nativeGetLastAudioError(handle))

    fun audioErrorEpoch(): Long =
        if (handle == 0L) 0L else AquaNative.nativeGetAudioErrorEpoch(handle)

    /** 五组快照；任一缺失返回 null（显示“正在收集数据”）。 */
    fun diagnostics(): AquaDiagnostics? {
        if (handle == 0L) return null
        return AquaDiagnostics.fromGroups(
            state = AquaStateDiag.fromArray(AquaNative.nativeGetStateDiag(handle)),
            stream = AquaStreamDiag.fromArray(AquaNative.nativeGetStreamDiag(handle)),
            net = AquaNetDiag.fromArray(AquaNative.nativeGetNetDiag(handle)),
            playout = AquaPlayoutDiag.fromArray(AquaNative.nativeGetPlayoutDiag(handle)),
            ledger = AquaLedgerDiag.fromArray(AquaNative.nativeGetLedgerDiag(handle)),
        )
    }

    /** 连接结果；尚未连接成功时返回 null。 */
    fun connectResult(): AquaConnectResult? {
        if (handle == 0L) return null
        val raw = AquaNative.nativeGetConnectResult(handle) ?: return null
        if (raw.size != 12) return null
        val addresses = AquaNative.nativeGetUdpAddresses(handle) ?: return null
        if (addresses.size != 2) return null
        return AquaConnectResult(
            sessionId = raw[0] and 0xFFFF_FFFFL,
            advertisedUdpPort = raw[1].toInt(),
            encoding = AquaEncoding.fromCode(raw[2].toInt()),
            channels = raw[3].toInt(),
            sampleRate = raw[4].toInt(),
            frameCount = raw[5].toInt(),
            codec = AquaCodec.fromCode(raw[6].toInt()),
            streamId = raw[7] and 0xFFFF_FFFFL,
            ssrc = raw[8] and 0xFFFF_FFFFL,
            packetMs = raw[9] / 1000.0,
            opusKbps = raw[10].toInt(),
            learnedUdpPort = raw[11].toInt(),
            advertisedUdpAddress = addresses[0].orEmpty(),
            learnedUdpAddress = addresses[1].orEmpty(),
        )
    }

    /** 显式切换播放设备：-1 = 跟随系统。返回 0 = 事务完成。 */
    fun setPlaybackDevice(deviceId: Int): Int =
        if (handle == 0L) ERR_NOT_CONNECTED
        else AquaNative.nativeSetPlaybackDevice(handle, deviceId)

    fun notifyDevicesChanged(deviceIds: IntArray) {
        if (handle != 0L) {
            AquaNative.nativeNotifyDevicesChanged(handle, deviceIds)
        }
    }

    /** 设备 id 对：[requested, stream]（"android:N"；空串 = 无 / 未知）。 */
    fun deviceIds(): Pair<String, String>? {
        if (handle == 0L) return null
        val ids = AquaNative.nativeGetDeviceIds(handle) ?: return null
        if (ids.size != 2) return null
        return ids[0].orEmpty() to ids[1].orEmpty()
    }

    companion object {
        const val STATUS_OK = 0
        const val STATUS_CREATE_FAILED = -1
        const val STATUS_SWITCH_PENDING = 6

        // C API 错误码（AQUA_ERR_*）
        const val ERR_NOT_CONNECTED = 3
    }
}
