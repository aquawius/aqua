package com.aquawius.aqua

import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.aquawius.aqua.AquaController.Companion.FOLLOW_SYSTEM_DEVICE_ID
import com.aquawius.aqua.AquaController.Companion.RECONNECT_DELAY_MS
import com.aquawius.aqua.native.AquaNativeConfig
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 应用级状态持有者：包住 [AquaClient]，暴露 Compose 可观察的配置 / 运行状态 / 日志。
 *
 * - 轮询模型：MainActivity 每 500ms 调一次 [poll]；诊断/连接结果每 1s 刷新。
 * - native 生命周期与查询全部经 [lifecycleExecutor]（单线程）串行执行；
 *   Compose 状态只允许主线程写（[onMain]）。
 * - core 终态即停；自动重连在 App 层：停止后延迟 [RECONNECT_DELAY_MS] 重建会话。
 * - 设备事件只转发：路由决策全在 core（notifyDevicesChanged）。
 *
 * 参数校验不在 App 复制：数值非法时 native start 返回失败，原因经
 * [AquaClient.lastError] 读回（core 的 validate_client_*）。
 */
class AquaController(
    initialServerIp: String = SettingsStore.DEFAULT_SERVER_IP,
    initialServerPort: String = SettingsStore.DEFAULT_SERVER_PORT,
    initialClientName: String = "aqua_android",
    initialUdpPortOverride: String = "",
    initialLogLevel: Int = -1,
    initialStream: StreamSettings = StreamSettings(),
    initialPlayback: PlaybackSettings = PlaybackPreset.DEFAULT.applyTo(PlaybackSettings()),
    initialPreset: PlaybackPreset = PlaybackPreset.DEFAULT,
    initialCustom: Boolean = false,
    initialAutoReconnect: Boolean = false,
    initialKeepScreenOn: Boolean = false,
    initialAllowSimultaneousPlayback: Boolean = false,
    initialPlaybackLowLatency: Boolean = true,
    private val onConnected: (AquaController) -> Unit = {},
) {
    private var client: AquaClient? = null

    // ---- 连接参数 ----
    var serverIp by mutableStateOf(initialServerIp)
    var serverPort by mutableStateOf(initialServerPort)
    var clientName by mutableStateOf(initialClientName)
    var udpPortOverride by mutableStateOf(initialUdpPortOverride)
    var logLevel by mutableIntStateOf(initialLogLevel)

    private val factoryClientName: String = initialClientName

    // ---- 流协商偏好（连接属性）----
    var stream by mutableStateOf(initialStream)

    // ---- 播放窗口（毫秒；连接属性）----
    var playback by mutableStateOf(initialPlayback)

    /** 当前预设。选中即自定义关闭；改滑块前要显式打开自定义。 */
    var playbackPreset by mutableStateOf(initialPreset)
    var playbackCustom by mutableStateOf(initialCustom)

    val playbackSlidersEnabled: Boolean get() = playbackCustom

    // ---- 应用设置 ----
    var autoReconnect by mutableStateOf(initialAutoReconnect)
    var keepScreenOn by mutableStateOf(initialKeepScreenOn)
    var allowSimultaneousPlayback by mutableStateOf(initialAllowSimultaneousPlayback)
    var playbackLowLatency by mutableStateOf(initialPlaybackLowLatency)

    // ---- 运行时状态（poll 刷新）----
    var state by mutableStateOf(AquaRuntimeState.CREATED)
        private set
    var isRunning by mutableStateOf(false)
        private set
    var connecting by mutableStateOf(false)
        private set
    var stopping by mutableStateOf(false)
        private set
    var reconnecting by mutableStateOf(false)
        private set
    var lastError by mutableStateOf("")
        private set
    var diagnostics by mutableStateOf<AquaDiagnostics?>(null)
        private set
    var rates by mutableStateOf<AquaRates?>(null)
        private set
    var connectResult by mutableStateOf<AquaConnectResult?>(null)
        private set

    // ---- 播放设备 ----
    var playbackDevices by mutableStateOf<List<android.media.AudioDeviceInfo>>(emptyList())
    var requestedPlaybackDeviceId by mutableStateOf("")
        private set
    var streamPlaybackDeviceId by mutableStateOf("")
        private set

    /** 未连接时选定的起步目标设备；-1 = 跟随系统。 */
    var pendingPlaybackDeviceId by mutableIntStateOf(FOLLOW_SYSTEM_DEVICE_ID)
    var switchNotice by mutableStateOf<String?>(null)
        private set

    var sessionDurationMs by mutableStateOf<Long?>(null)
        private set

    private var hasEverPlayed = false
    private var connectAttempted = false
    /** 本次失败是否值得自动重试（配置类失败 = false）。 */
    private var reconnectAllowed = true
    private var stopDetectedAtMs = 0L
    private var sessionStartMs = 0L

    @Volatile
    private var userDisconnected = false

    @Volatile
    private var destroyed = false

    private val lifecycleExecutor: ExecutorService =
        Executors.newSingleThreadExecutor { r ->
            Thread(r, "aqua-lifecycle").apply { isDaemon = true }
        }

    private val pollPending = AtomicBoolean(false)
    private val mainHandler = Handler(Looper.getMainLooper())

    // 播放设备快照（主线程写、executor 读；连接成功后重推作新会话基线）。
    @Volatile
    private var lastFullDeviceIds: IntArray = IntArray(0)

    // 切换/错误事件检测基准（主线程独占）。
    private var lastSwitchSeq = -1
    private var lastAudioErrorEpoch = -1L
    private var playbackErrorActive = false
    private var absorbNextDeviceChange = false
    private var switchNoticeShownAtMs = 0L
    private var pollTickCount = 0
    private val rateSampler = RateSampler()

    // ---- 简要日志 ----
    val log = mutableStateListOf<String>()

    /** 连接前置动作（MainActivity 注入）：请求通知授权、启动前台服务。 */
    var onConnectRequested: (() -> Unit)? = null

    /** 稳态心跳周期（ms）：association 建立后固定 1000ms，仅用于“距上次 ACK”的分母。 */
    val steadyHeartbeatIntervalMs: Int
        get() = CORE_HEARTBEAT_INTERVAL_MS

    /** 自动重连激活：开关开 + 非用户主动断开。 */
    val autoReconnectActive: Boolean
        get() = autoReconnect && !userDisconnected

    /** 首次连接未成功即停止：用于“连接失败”横幅。 */
    val connectionFailed: Boolean
        get() = connectAttempted && !hasEverPlayed && !connecting && !stopping &&
            (state == AquaRuntimeState.STOPPED || state == AquaRuntimeState.CREATED)

    // ---- 配置编辑（只在自定义模式下由 UI 调用）----

    /** 套用预设：整组覆盖窗口/断流参数，保留三个开关；退出自定义。 */
    fun applyPlaybackPreset(preset: PlaybackPreset) {
        playbackPreset = preset
        playbackCustom = false
        playback = preset.applyTo(playback)
        appendLog("套用预设「${preset.label}」（下次连接生效）")
    }

    /** 自定义开关：关闭时回到当前预设的整组值（避免“标签是预设、数值是自定义”）。 */
    fun setPlaybackCustomEnabled(enabled: Boolean) {
        if (enabled == playbackCustom) return
        if (enabled) {
            playbackCustom = true
            return
        }
        playback = playbackPreset.applyTo(playback)
        playbackCustom = false
        appendLog("已切回预设「${playbackPreset.label}」（下次连接生效）")
    }

    /** 改播放参数：只在自定义模式下生效（预设模式下先由 UI 打开自定义）。 */
    fun updatePlayback(transform: (PlaybackSettings) -> PlaybackSettings) {
        if (!playbackCustom) return
        playback = transform(playback)
    }

    fun updateStream(transform: (StreamSettings) -> StreamSettings) {
        stream = transform(stream)
    }

    /** 三个播放开关独立于预设/自定义，随时可改（下次连接生效）。 */
    fun setConcealment(enabled: Boolean) {
        playback = playback.copy(concealment = enabled)
    }

    fun setSplice(enabled: Boolean) {
        playback = playback.copy(splice = enabled)
    }

    fun setRateControl(enabled: Boolean) {
        playback = playback.copy(rateControl = enabled)
    }

    /** 恢复默认值（连接参数 + 流协商 + 播放预设 + 日志级别）。 */
    fun restoreDefaults() {
        serverIp = SettingsStore.DEFAULT_SERVER_IP
        serverPort = SettingsStore.DEFAULT_SERVER_PORT
        clientName = factoryClientName
        udpPortOverride = ""
        logLevel = -1
        stream = StreamSettings()
        playbackPreset = PlaybackPreset.DEFAULT
        playbackCustom = false
        playback = playbackPreset.applyTo(PlaybackSettings())
        appendLog("已恢复默认值")
    }

    // ---- 连接 / 断开 ----

    /**
     * 连接（后台线程）：构造配置快照 → 新建句柄 → start()。
     * 立即返回：connecting=true + STARTING 即时可见，native 阻塞不冻结 UI。
     */
    fun connect(reconnect: Boolean = false) {
        if (destroyed || isRunning || connecting || stopping) return
        onConnectRequested?.invoke()

        val snapshot = AquaNativeConfig(
            serverIp = serverIp.trim().ifBlank { SettingsStore.DEFAULT_SERVER_IP },
            serverPort = serverPort.trim().toIntOrNull()?.takeIf { it in 1..65535 }
                ?: SettingsStore.DEFAULT_SERVER_PORT.toInt(),
            clientName = clientName.trim().ifBlank { "aqua_android" },
            udpPortOverride = udpPortOverride.trim().toIntOrNull()
                ?.takeIf { it in 1..65535 } ?: 0,
            logLevel = logLevel,
            stream = stream,
            playback = playback,
            deviceBufferFrames = 0, // AAudio 自选容量
            initialDeviceId = pendingPlaybackDeviceId,
            lowLatency = playbackLowLatency,
            preferCurrent = false,
        )

        connecting = true
        reconnecting = reconnect
        connectAttempted = true
        reconnectAllowed = true
        lastError = ""
        userDisconnected = false
        stopDetectedAtMs = 0L
        sessionStartMs = 0L
        sessionDurationMs = null
        rates = null
        rateSampler.reset()
        state = AquaRuntimeState.STARTING
        appendLog(if (reconnect) "自动重连 ${snapshot.serverIp}" else "连接 ${formatHostPort(snapshot.serverIp, snapshot.serverPort)}")
        appendLog(
            "流协商：${stream.codec.label} / ${stream.packet.label} / " +
                StreamSettings.opusBitrateLabel(stream.opusKbps),
        )
        appendLog(
            "播放参数：容量 ${playback.capacityMs} ms / 起步 ${playback.startupTargetMs} ms / " +
                (if (playback.fixedTargetMs > 0) "固定 ${playback.fixedTargetMs} ms" else "自适应") +
                " / 断流上限 ${playback.stallPeakCapMs} ms / 衰减 ${playback.stallPeakDecayMsPerSec} ms/s",
        )

        hasEverPlayed = false

        submit {
            try {
                if (userDisconnected) {
                    appendLog("连接已取消")
                    return@submit
                }
                releaseClient()
                val newClient = AquaClient(snapshot)
                client = newClient
                val rc = newClient.connect()
                if (rc != AquaClient.STATUS_OK) {
                    val nativeReason = newClient.lastError()
                    // 配置类失败（native 给出了可读原因）重试也没用；网络/设备类
                    // 失败没有原因串，允许自动重连继续退避。
                    reconnectAllowed = nativeReason.isBlank()
                    val reason = nativeReason.ifBlank {
                        val err = newClient.lastAudioError()
                        if (err != AquaAudioError.NONE) {
                            err.label
                        } else {
                            "无法连接服务器 ${formatHostPort(snapshot.serverIp, snapshot.serverPort)}"
                        }
                    }
                    onMain {
                        lastError = reason
                        appendLog("连接失败: $reason")
                    }
                } else if (userDisconnected) {
                    newClient.stop()
                    appendLog("连接已被取消")
                } else {
                    val resync = lastFullDeviceIds.copyOf()
                    if (resync.isNotEmpty()) {
                        newClient.notifyDevicesChanged(resync)
                    }
                    onMain {
                        lastError = ""
                        appendLog("start → rc=$rc")
                    }
                }
            } finally {
                onMain {
                    connecting = false
                    reconnecting = false
                }
            }
        }
    }

    /** 断开（后台 stop，非阻塞返回）。stop 后句柄保留到下次 connect。 */
    fun disconnect() {
        if (!isRunning && !connecting && !stopping) return
        userDisconnected = true
        stopping = true
        appendLog("断开连接")
        isRunning = false
        submit {
            try {
                client?.stop()
            } finally {
                onMain { stopping = false }
            }
        }
    }

    // ---- 轮询 ----

    fun poll() {
        if (!pollPending.compareAndSet(false, true)) return
        submit {
            try {
                pollLocked()
            } finally {
                pollPending.set(false)
            }
        }
    }

    private fun pollLocked() {
        val current = client ?: return
        val runtimeState = current.state()
        val stopReason = if (runtimeState == AquaRuntimeState.STOPPED && !userDisconnected) {
            stopReasonOf(current)
        } else {
            null
        }
        val epoch = current.audioErrorEpoch()
        val audioError = current.lastAudioError()
        val refreshDiag = ++pollTickCount >= POLL_TICKS_PER_DIAG
        if (refreshDiag) pollTickCount = 0
        val snapshot = if (refreshDiag) current.diagnostics() else null
        val connection = if (refreshDiag) current.connectResult() else null
        val deviceIds = if (refreshDiag) current.deviceIds() else null
        onMain {
            applyPoll(
                runtimeState,
                stopReason,
                epoch,
                audioError,
                snapshot,
                connection,
                deviceIds,
                diagnosticsRefreshed = refreshDiag,
            )
        }
    }

    private fun applyPoll(
        runtimeState: AquaRuntimeState,
        stopReason: String?,
        epoch: Long,
        audioError: AquaAudioError,
        snapshot: AquaDiagnostics?,
        connection: AquaConnectResult?,
        deviceIds: Pair<String, String>?,
        diagnosticsRefreshed: Boolean,
    ) {
        val now = android.os.SystemClock.elapsedRealtime()
        if (switchNotice != null && now - switchNoticeShownAtMs > SWITCH_NOTICE_MS) {
            switchNotice = null
        }

        if (runtimeState != state) {
            state = runtimeState
            appendLog("状态: ${runtimeState.label}")
            if (runtimeState == AquaRuntimeState.RUNNING) {
                hasEverPlayed = true
                if (sessionStartMs == 0L) sessionStartMs = now
                onConnected(this)
            }
            if (runtimeState == AquaRuntimeState.STOPPED && !userDisconnected) {
                stopDetectedAtMs = now
                if (!stopReason.isNullOrEmpty() && hasEverPlayed) {
                    lastError = stopReason
                    appendLog("错误: $stopReason")
                }
            }
        }

        val running = runtimeState == AquaRuntimeState.RUNNING ||
            runtimeState == AquaRuntimeState.DEGRADED
        if (running != isRunning && !stopping) isRunning = running
        if (running && sessionStartMs != 0L) sessionDurationMs = now - sessionStartMs

        if (runtimeState == AquaRuntimeState.STOPPED && autoReconnectActive && !connecting &&
            reconnectAllowed && stopDetectedAtMs != 0L &&
            now - stopDetectedAtMs >= RECONNECT_DELAY_MS
        ) {
            stopDetectedAtMs = 0L
            connect(reconnect = true)
        }

        if (runtimeState == AquaRuntimeState.STOPPED) {
            connectResult = null
            diagnostics = null
            rates = null
            rateSampler.reset()
            requestedPlaybackDeviceId = ""
            streamPlaybackDeviceId = ""
            switchNotice = null
            lastSwitchSeq = -1
            absorbNextDeviceChange = false
            lastAudioErrorEpoch = -1L
            playbackErrorActive = false
            return
        }

        if (epoch != lastAudioErrorEpoch) {
            lastAudioErrorEpoch = epoch
            if (audioError != AquaAudioError.NONE) {
                playbackErrorActive = true
                showSwitchNotice(audioError.label)
                appendLog("错误: ${audioError.label}")
            } else if (playbackErrorActive) {
                playbackErrorActive = false
                appendLog("音频错误已恢复")
            }
        }

        if (snapshot != null) {
            diagnostics = snapshot
            rates = rateSampler.sample(snapshot, now)
            connectResult = connection
            val notified = detectSwitchDegradation(snapshot)
            deviceIds?.let { (requested, streamDevice) ->
                requestedPlaybackDeviceId = requested
                val changed = streamPlaybackDeviceId.isNotEmpty() && streamDevice.isNotEmpty() &&
                    streamDevice != streamPlaybackDeviceId
                if (changed && !notified && !absorbNextDeviceChange && isRunning) {
                    showSwitchNotice("播放设备已切换")
                    appendLog("播放设备已切换: $streamPlaybackDeviceId -> $streamDevice")
                }
                streamPlaybackDeviceId = streamDevice
            }
            absorbNextDeviceChange = false
        } else if (diagnosticsRefreshed) {
            // 刷新拍拿不到完整快照（JNI/字段数异常）：清空而不是继续展示旧值。
            diagnostics = null
            rates = null
            rateSampler.reset()
        }
    }

    private fun stopReasonOf(current: AquaClient): String {
        val error = current.lastAudioError()
        if (error != AquaAudioError.NONE) return error.label
        if (current.diagnostics()?.heartbeatFailed == true) return "服务器无响应（Heartbeat 失败）"
        return "连接已中断"
    }

    // ---- 设备路由 ----

    fun updatePlaybackDevices(devices: List<android.media.AudioDeviceInfo>) {
        playbackDevices = devices.filter { AudioDeviceMonitor.isSelectableOutput(it) }
        val ids = IntArray(devices.size) { devices[it].id }
        lastFullDeviceIds = ids.copyOf()
        submit { client?.notifyDevicesChanged(ids) }
    }

    fun setPlaybackDevice(deviceId: Int, userInitiated: Boolean = true) {
        if (!isRunning) {
            pendingPlaybackDeviceId = deviceId
            return
        }
        submit {
            val current = client ?: return@submit
            val rc = current.setPlaybackDevice(deviceId)
            if (rc != AquaClient.STATUS_OK) {
                appendLog("切换播放设备失败（rc=$rc）")
                return@submit
            }
            val diag = current.diagnostics()
            val outcome = diag?.switchOutcome
            onMain {
                diag?.switchSeq?.let { lastSwitchSeq = it }
                absorbNextDeviceChange = true
                appendLog(
                    if (userInitiated) "播放设备切换：${outcome?.label ?: "未知"}"
                    else "自动跟随系统输出：${outcome?.label ?: "未知"}",
                )
                when (outcome) {
                    AquaSwitchOutcome.SWITCHED ->
                        if (userInitiated) showSwitchNotice("已切换播放设备")

                    AquaSwitchOutcome.ROLLED_BACK -> showSwitchNotice("切换失败，已恢复原设备")
                    AquaSwitchOutcome.FELL_BACK_TO_SYSTEM ->
                        showSwitchNotice("目标设备不可用，已回退系统输出")

                    else -> {}
                }
            }
        }
    }

    private fun detectSwitchDegradation(snapshot: AquaDiagnostics): Boolean {
        val seqChanged = lastSwitchSeq >= 0 && snapshot.switchSeq != lastSwitchSeq
        lastSwitchSeq = snapshot.switchSeq
        if (!isRunning || !seqChanged) return false
        return when (snapshot.switchOutcome) {
            AquaSwitchOutcome.SWITCHED -> {
                showSwitchNotice("播放设备已切换")
                true
            }

            AquaSwitchOutcome.ROLLED_BACK -> {
                showSwitchNotice("切换失败，已恢复原设备")
                true
            }

            AquaSwitchOutcome.FELL_BACK_TO_SYSTEM -> {
                showSwitchNotice("设备已断开，已回退系统输出")
                true
            }

            AquaSwitchOutcome.FATAL -> {
                showSwitchNotice("切换失败：所有候选设备都打不开，播放已停止")
                true
            }

            else -> false
        }
    }

    private fun showSwitchNotice(text: String) {
        switchNotice = text
        switchNoticeShownAtMs = android.os.SystemClock.elapsedRealtime()
    }

    // ---- 生命周期 ----

    private fun submit(block: () -> Unit) {
        if (destroyed) return
        try {
            lifecycleExecutor.execute(block)
        } catch (_: java.util.concurrent.RejectedExecutionException) {
            // 执行器已关闭：句柄已释放，无后续动作需要执行。
        }
    }

    private fun onMain(block: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) block() else mainHandler.post(block)
    }

    private fun appendLog(line: String) {
        onMain {
            log.add(line)
            if (log.size > 500) log.removeRange(0, log.size - 500)
        }
    }

    private fun releaseClient() {
        client?.destroy()
        client = null
    }

    fun destroy() {
        submit {
            try {
                releaseClient()
            } finally {
                destroyed = true
                lifecycleExecutor.shutdown()
            }
        }
    }

    companion object {
        /** 自动重连延迟（停止检出起算）：停止期可见 + 失败重试退避。 */
        private const val RECONNECT_DELAY_MS = 3000L

        /** 诊断刷新节流：每 N 个 poll tick（500ms）刷新一次（1s）。 */
        private const val POLL_TICKS_PER_DIAG = 2

        /** 切换降级横幅显示时长。 */
        private const val SWITCH_NOTICE_MS = 5000L

        /** 服务端 Connect 对 client_name 的硬上限（core 同值）。 */
        const val CORE_MAX_CLIENT_NAME_BYTES = 128

        /** 稳态心跳周期（ms）：core HEARTBEAT_INTERVAL；仅用于“距上次 ACK”的分母。 */
        const val CORE_HEARTBEAT_INTERVAL_MS = 1000

        /** “跟随系统”设备 id（JNI 契约：负值 = 跟随系统）。 */
        const val FOLLOW_SYSTEM_DEVICE_ID = -1
    }
}
