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

    /** 句柄已进入终态且没有待重连：停止后续轮询，避免 STOPPED 后每秒拉五组快照。 */
    @Volatile
    private var clientTerminal = false

    // ---- 连接参数 ----
    var serverIp by mutableStateOf(initialServerIp)
    var serverPort by mutableStateOf(initialServerPort)
    var clientName by mutableStateOf(
        truncateJniUtf8(initialClientName, CORE_MAX_CLIENT_NAME_BYTES),
    )
    var udpPortOverride by mutableStateOf(initialUdpPortOverride)
    var logLevel by mutableIntStateOf(initialLogLevel)

    private val factoryClientName: String = initialClientName

    // ---- 流协商偏好（连接属性）----
    var stream by mutableStateOf(initialStream)

    // ---- 播放窗口（毫秒；连接属性）----
    // 加载时只整理容量/起步项；非法 floor 原样交给 Core/last_error，不静默夹制。
    var playback by mutableStateOf(initialPlayback.sanitized())

    /** 当前预设。选中即自定义关闭；改滑块前要显式打开自定义。 */
    var playbackPreset by mutableStateOf(initialPreset)
    var playbackCustom by mutableStateOf(initialCustom)

    val playbackSlidersEnabled: Boolean get() = playbackCustom

    // ---- 应用设置 ----
    private var autoReconnectState by mutableStateOf(initialAutoReconnect)
    var autoReconnect: Boolean
        get() = autoReconnectState
        set(value) {
            autoReconnectState = value
            // STOPPED 后轮询可能已经收停；重新打开自动重连时恢复轮询，
            // 让 3s 退避重新有机会触发。若当时没有停止时间戳（例如服务
            // 已收停后用户才打开开关），补一个从现在起算的退避起点。
            if (value && client != null) {
                clientTerminal = false
                if (state == AquaRuntimeState.STOPPED && stopDetectedAtMs == 0L) {
                    stopDetectedAtMs = android.os.SystemClock.elapsedRealtime()
                }
            }
        }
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
    /** 已连接但诊断快照不可用时的可读原因；空串 = 正常/尚未刷新。 */
    var diagnosticsError by mutableStateOf("")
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
    @Volatile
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
    private var lastSwitchOutcome: AquaSwitchOutcome? = null
    private var lastAudioErrorEpoch = -1L
    private var playbackErrorActive = false
    private var audioErrorText = ""
    private var absorbNextDeviceChange = false
    private var switchNoticeShownAtMs = 0L
    private var pollTickCount = 0
    private val rateSampler = RateSampler()

    // ---- 简要日志 ----
    val log = mutableStateListOf<String>()

    /** 连接前置动作（MainActivity 注入）：请求通知授权、启动前台服务。 */
    var onConnectRequested: (() -> Unit)? = null

    /** 真正会安排下一次重连：自动重连开、非用户主动断开、且本次失败允许重试。 */
    val willAutoReconnect: Boolean
        get() = autoReconnect && !userDisconnected && reconnectAllowed

    /** 首次连接未成功即停止：用于“连接失败”横幅。 */
    val connectionFailed: Boolean
        get() = !userDisconnected && connectAttempted && !hasEverPlayed && !connecting && !stopping &&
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

    /**
     * 容量是窗口的物理上限；改小它时必须同时收窄依赖它的两项：
     * - 起步目标不能超过容量的 2/3（core 的起步上限）；
     * - target 下限必须严格小于容量 − 20 ms。
     * 这里主动收窄，而不是等连接时被 core 拒绝。
     */
    fun updateCapacityMs(value: Int) {
        if (!playbackCustom) return
        val capacity = value.coerceIn(MIN_CAPACITY_MS, MAX_CAPACITY_MS)
        val maxStartup = capacity * 2 / 3
        val maxTarget = maxTargetFor(capacity)
        playback = playback.copy(
            capacityMs = capacity,
            startupTargetMs = playback.startupTargetMs.coerceAtMost(maxStartup),
            floorTargetMs = playback.floorTargetMs.coerceIn(0, maxTarget),
        )
    }

    /**
     * 起步目标只能落在容量的 2/3 以内。把它调大时容量自动跟上（至少 1.5×），
     * 这就是界面上“起步变大、容量跟着动”的那条联动。
     */
    fun updateStartupTargetMs(value: Int) {
        if (!playbackCustom) return
        val startup = value.coerceIn(0, MAX_STARTUP_TARGET_MS)
        val neededCapacity = ((startup * 3 + 1) / 2).coerceAtMost(MAX_CAPACITY_MS)
        val capacity = maxOf(playback.capacityMs, neededCapacity)
        val maxStartup = capacity * 2 / 3
        playback = playback.copy(
            startupTargetMs = startup.coerceAtMost(maxStartup),
            capacityMs = capacity,
        )
    }

    /**
     * 手工 target 下限必须严格小于 T_max；调大时容量自动跟上，
     * 避免用户先填一个必然被拒绝的值。
     */
    fun updateFloorTargetMs(value: Int) {
        if (!playbackCustom) return
        val floor = value.coerceAtLeast(0)
        if (floor == 0) {
            playback = playback.copy(floorTargetMs = 0)
            return
        }
        val capacity = maxOf(playback.capacityMs, (floor + TARGET_HEADROOM_MS + 1)
            .coerceAtMost(MAX_CAPACITY_MS))
        val maxTarget = maxTargetFor(capacity)
        playback = playback.copy(
            capacityMs = capacity,
            floorTargetMs = floor.coerceAtMost(maxTarget),
        )
    }

    private fun maxTargetFor(capacityMs: Int): Int =
        (capacityMs - TARGET_HEADROOM_MS - 1).coerceAtLeast(0)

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
        pendingPlaybackDeviceId = FOLLOW_SYSTEM_DEVICE_ID
        appendLog("已恢复默认值")
    }

    // ---- 连接 / 断开 ----

    /**
     * 连接（后台线程）：构造配置快照 → 新建句柄 → start()。
     * 立即返回：connecting=true + STARTING 即时可见，native 阻塞不冻结 UI。
     */
    fun connect(reconnect: Boolean = false) {
        if (destroyed || isRunning || connecting || stopping) return
        val port = serverPort.trim().toIntOrNull()
        if (port == null || port !in 1..65535) {
            // 不静默改成 50051：否则界面显示 99999、实际连到默认端口，很难排查。
            connectAttempted = true
            hasEverPlayed = false
            userDisconnected = false
            reconnectAllowed = false
            connecting = false
            reconnecting = false
            stopping = false
            state = AquaRuntimeState.STOPPED
            lastError = "控制端口无效（需要 1–65535）"
            appendLog("连接失败: $lastError")
            return
        }
        // 先清掉上一次的瞬时提示，再触发 onConnectRequested；这样前台服务启动
        // 失败时 reportExternalNotice() 写入的提示不会被后面的初始化覆盖。
        switchNotice = null
        onConnectRequested?.invoke()

        val snapshot = AquaNativeConfig(
            serverIp = serverIp.trim().ifBlank { SettingsStore.DEFAULT_SERVER_IP },
            serverPort = port,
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
        clientTerminal = false
        lastError = ""
        audioErrorText = ""
        userDisconnected = false
        stopDetectedAtMs = 0L
        sessionStartMs = 0L
        sessionDurationMs = null
        diagnostics = null
        diagnosticsError = ""
        connectResult = null
        rates = null
        rateSampler.reset()
        requestedPlaybackDeviceId = ""
        streamPlaybackDeviceId = ""
        state = AquaRuntimeState.STARTING
        appendLog(if (reconnect) "自动重连 ${snapshot.serverIp}" else "连接 ${formatHostPort(snapshot.serverIp, snapshot.serverPort)}")
        appendLog(
            "流协商：${stream.codec.label} / ${stream.packet.label} / " +
                StreamSettings.opusBitrateLabel(stream.opusKbps),
        )
        appendLog(
            "播放参数：容量 ${playback.capacityMs} ms / 起步 ${playback.startupTargetMs} ms / " +
                "target下限 ${playback.floorTargetMs} ms / 断流上限 ${playback.stallPeakCapMs} ms / " +
                "衰减 ${playback.stallPeakDecayMsPerSec} ms/s",
        )

        hasEverPlayed = false

        submit {
            try {
                if (userDisconnected) {
                    appendLog("连接已取消")
                    onMain { state = AquaRuntimeState.STOPPED }
                    return@submit
                }
                releaseClient()
                val newClient = AquaClient(snapshot)
                client = newClient
                val rc = newClient.connect()
                if (userDisconnected) {
                    newClient.stop()
                    appendLog("连接已被取消")
                    onMain { state = AquaRuntimeState.STOPPED }
                    return@submit
                }
                if (rc != AquaClient.STATUS_OK) {
                    val nativeReason = newClient.lastError()
                    // 初次 start 失败一律保守 fail-fast：native 已给出可读原因时，
                    // 确定性拒绝/配置错误不每 3 秒重试。已经建立过会话后的重连
                    // 仍保留退避重试，避免服务器重启期间一次失败就永久放弃。
                    reconnectAllowed = reconnect || (
                        nativeReason.isBlank() &&
                            newClient.state() != AquaRuntimeState.CREATED
                        )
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
                } else {
                    val resync = lastFullDeviceIds.copyOf()
                    if (resync.isNotEmpty()) {
                        newClient.notifyDevicesChanged(resync)
                    }
                    onMain {
                        lastError = ""
                        appendLog("start 返回码 $rc")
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
        val pendingReconnect = state == AquaRuntimeState.STOPPED && willAutoReconnect
        if (!isRunning && !connecting && !stopping && !pendingReconnect) return
        userDisconnected = true
        reconnectAllowed = false
        stopDetectedAtMs = 0L
        stopping = true
        lastError = ""
        appendLog(if (pendingReconnect) "取消自动重连" else "断开连接")
        isRunning = false
        submit {
            try {
                client?.stop()
            } finally {
                onMain {
                    stopping = false
                    clientTerminal = true
                    if (!isRunning) state = AquaRuntimeState.STOPPED
                }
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
        if (clientTerminal) return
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
            if (runtimeState == AquaRuntimeState.RUNNING ||
                runtimeState == AquaRuntimeState.DEGRADED
            ) {
                hasEverPlayed = true
                if (sessionStartMs == 0L) sessionStartMs = now
                onConnected(this)
            }
            if (runtimeState == AquaRuntimeState.STOPPED && !userDisconnected) {
                stopDetectedAtMs = now
                if (!stopReason.isNullOrEmpty()) {
                    // 新的终止原因优先，避免旧音频错误长期占着主页小字。
                    lastError = stopReason
                    if (hasEverPlayed) appendLog("错误: $stopReason")
                }
            }
        }

        val running = runtimeState == AquaRuntimeState.RUNNING ||
            runtimeState == AquaRuntimeState.DEGRADED
        if (running != isRunning && !stopping) isRunning = running
        if (running && sessionStartMs != 0L) sessionDurationMs = now - sessionStartMs

        if (runtimeState == AquaRuntimeState.STOPPED && willAutoReconnect && !connecting &&
            stopDetectedAtMs != 0L &&
            now - stopDetectedAtMs >= RECONNECT_DELAY_MS
        ) {
            stopDetectedAtMs = 0L
            connect(reconnect = true)
        }

        if (runtimeState == AquaRuntimeState.STOPPED) {
            connectResult = null
            diagnostics = null
            diagnosticsError = ""
            rates = null
            rateSampler.reset()
            requestedPlaybackDeviceId = ""
            streamPlaybackDeviceId = ""
            switchNotice = null
            lastSwitchSeq = -1
            lastSwitchOutcome = null
            absorbNextDeviceChange = false
            lastAudioErrorEpoch = -1L
            playbackErrorActive = false
            // 没有安排自动重连时，这个句柄不会再产生需要轮询的变化；有重连
            // 计划时必须继续 poll，否则 3s 退避永远不会被触发。
            if (!connecting && !willAutoReconnect) {
                clientTerminal = true
            }
            return
        }

        if (epoch != lastAudioErrorEpoch) {
            lastAudioErrorEpoch = epoch
            if (audioError != AquaAudioError.NONE) {
                playbackErrorActive = true
                audioErrorText = audioError.label
                // 不只弹 5 秒横幅：状态横幅保留错误，直到错误 epoch 显示已恢复。
                lastError = audioError.label
                showSwitchNotice(audioError.label)
                appendLog("错误: ${audioError.label}")
            } else if (playbackErrorActive) {
                playbackErrorActive = false
                if (lastError == audioErrorText) lastError = ""
                audioErrorText = ""
                appendLog("音频错误已恢复")
            }
        }

        if (snapshot != null) {
            diagnostics = snapshot
            diagnosticsError = ""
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
            // 刷新拍拿不到完整快照（JNI/字段数异常）：清空而不是继续展示旧值，
            // 并把原因留给首页占位卡，避免永远显示“正在收集数据”。
            diagnostics = null
            val message = "诊断数据不可用（core/App 字段不匹配，详见日志）"
            val isNewFailure = diagnosticsError != message
            diagnosticsError = message
            rates = null
            rateSampler.reset()
            if (isNewFailure) appendLog(message)
        }
    }

    private fun stopReasonOf(current: AquaClient): String {
        val error = current.lastAudioError()
        if (error != AquaAudioError.NONE) return error.label
        // core 已把控制面死亡原因折叠成一行短文案；优先于 App 自己的兜底。
        val nativeReason = current.lastError()
        if (nativeReason.isNotEmpty()) return nativeReason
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

    /** 非 native 错误（音频焦点、前台服务）也走同一条 UI 通知 + 日志通道。 */
    fun reportExternalNotice(message: String) {
        if (message.isBlank()) return
        showSwitchNotice(message)
        appendLog(message)
    }

    fun setPlaybackDevice(deviceId: Int) {
        // 无论当前是否在播放，都记住选择：下一次连接仍以它为起步目标。
        pendingPlaybackDeviceId = deviceId
        if (!isRunning) return
        submit {
            val current = client ?: return@submit
            val rc = current.setPlaybackDevice(deviceId)
            if (rc == AquaClient.STATUS_SWITCH_PENDING) {
                // 回滚重试由 core 的 500ms supervision tick 继续驱动；这里不是失败。
                // 记录当前序号，后续 poll 用最终 switch_seq/outcome 通知用户。
                val diag = current.diagnostics()
                onMain {
                    diag?.switchSeq?.let { lastSwitchSeq = it }
                    lastSwitchOutcome = diag?.switchOutcome
                    showSwitchNotice("设备切换重试中")
                    appendLog("播放设备切换：重试中")
                }
                return@submit
            }
            if (rc != AquaClient.STATUS_OK) {
                appendLog("切换播放设备失败（返回码 $rc）")
                return@submit
            }
            val diag = current.diagnostics()
            val outcome = diag?.switchOutcome
            onMain {
                diag?.switchSeq?.let { lastSwitchSeq = it }
                lastSwitchOutcome = outcome
                // 只有真正换了输出才压掉一次设备变化通知；失败/回滚没有
                // 设备变化，不能把下一次真实的插拔事件误吞掉。
                absorbNextDeviceChange = outcome == AquaSwitchOutcome.SWITCHED ||
                    outcome == AquaSwitchOutcome.FELL_BACK_TO_SYSTEM
                appendLog("播放设备切换：${outcome?.label ?: "未知"}")
                when (outcome) {
                    AquaSwitchOutcome.SWITCHED -> showSwitchNotice("已切换播放设备")
                    AquaSwitchOutcome.ROLLED_BACK -> showSwitchNotice("切换失败，已恢复原设备")
                    AquaSwitchOutcome.FELL_BACK_TO_SYSTEM ->
                        showSwitchNotice("目标设备不可用，已回退系统输出")

                    AquaSwitchOutcome.FATAL -> showSwitchNotice("切换播放设备失败")
                    else -> {}
                }
            }
        }
    }

    private fun detectSwitchDegradation(snapshot: AquaDiagnostics): Boolean {
        val changed = lastSwitchSeq >= 0 &&
            (snapshot.switchSeq != lastSwitchSeq || snapshot.switchOutcome != lastSwitchOutcome)
        lastSwitchSeq = snapshot.switchSeq
        lastSwitchOutcome = snapshot.switchOutcome
        if (!isRunning || !changed) return false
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
        /** 播放窗口滑块的结构边界（毫秒）。 */
        private const val MIN_CAPACITY_MS = 15
        private const val MAX_CAPACITY_MS = 2000
        private const val MAX_STARTUP_TARGET_MS = 600
        private const val TARGET_HEADROOM_MS = 20

        /** 自动重连延迟（停止检出起算）：停止期可见 + 失败重试退避。 */
        private const val RECONNECT_DELAY_MS = 3000L

        /** 诊断刷新节流：每 N 个 poll tick（500ms）刷新一次（1s）。 */
        private const val POLL_TICKS_PER_DIAG = 2

        /** 切换降级横幅显示时长。 */
        private const val SWITCH_NOTICE_MS = 5000L

        /** 服务端 Connect 对 client_name 的硬上限（core 同值）。 */
        const val CORE_MAX_CLIENT_NAME_BYTES = 128

        /**
         * 按标准 UTF-8 字节数截断，且不拆开码点：ASCII/NUL 1 字节、补充平面 4 字节。
         * JNI 显式把 UTF-16 转标准 UTF-8，不再使用 GetStringUTFChars 的 Modified UTF-8。
         * 孤立代理项由 JNI 替换为 U+FFFD（3 字节），这里按同样的 3 字节预算。
         */
        fun truncateJniUtf8(value: String, maxBytes: Int): String {
            if (maxBytes <= 0) return ""
            if (utf8Bytes(value) <= maxBytes) return value
            val builder = StringBuilder()
            var used = 0
            var index = 0
            while (index < value.length) {
                val codePoint = value.codePointAt(index)
                val bytes = utf8CodePointBytes(codePoint)
                if (used + bytes > maxBytes) break
                builder.appendCodePoint(codePoint)
                used += bytes
                index += Character.charCount(codePoint)
            }
            return builder.toString()
        }

        private fun utf8Bytes(value: String): Int {
            var bytes = 0
            var index = 0
            while (index < value.length) {
                val codePoint = value.codePointAt(index)
                bytes += utf8CodePointBytes(codePoint)
                index += Character.charCount(codePoint)
            }
            return bytes
        }

        private fun utf8CodePointBytes(codePoint: Int): Int = when (codePoint) {
            0 -> 1
            in 1..0x7F -> 1
            in 0x80..0x7FF -> 2
            in 0x800..0xFFFF -> 3
            else -> 4
        }

        /** “跟随系统”设备 id（JNI 契约：负值 = 跟随系统）。 */
        const val FOLLOW_SYSTEM_DEVICE_ID = -1
    }
}
