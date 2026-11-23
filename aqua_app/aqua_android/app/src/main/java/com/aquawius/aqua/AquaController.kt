package com.aquawius.aqua

import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableDoubleStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.aquawius.aqua.AquaController.Companion.FOLLOW_SYSTEM_DEVICE_ID
import com.aquawius.aqua.AquaController.Companion.RECONNECT_DELAY_MS
import java.util.Locale
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 应用级状态持有者：包住 AquaClient，暴露 Compose 可观察的配置 / 运行状态 / 简要日志。
 *
 * - 轮询模型：MainActivity 的 LaunchedEffect 周期调用 [poll] 拉取 state/diagnostics。
 * - 生命周期：connect() 每次都释放旧句柄再新建（C API 一个句柄只 start 一次）。
 * - native 串行化：create/start/stop/destroy 与 poll 的 native 读全部经
 *   [lifecycleExecutor]（单线程）排队执行，满足 C API"生命周期需串行调用"契约
 *   （老项目靠主线程同步调用躲开了此坑——代价是 UI 冻结；这里两全）。
 * - 连接在后台线程执行（native start 阻塞至 gRPC 完成，最长约 3s），
 *   点击后立即置 connecting=true + STARTING，UI 不冻结、即时反馈"连接中"。
 * - 重连在 UI/Controller 层实现（core 契约为"终态即停"）：
 *   播放异常停止（STOPPED 且非用户主动断开）→ 横幅显示"已停止" →
 *   [RECONNECT_DELAY_MS] 后（开关开启时）后台重建会话。停止期可见，
 *   快速失败与慢失败统一退避。
 * - 持久化：成功进入播放态后经 [onConnected] 回调保存服务器地址。
 */
class AquaController(
    initialServerIp: String = "192.168.1.100",
    initialCapacityMs: Int = 0,  // 0 = core 默认 110 ms
    initialHeartbeatHandshakeIntervalMs: Int = 0,    // 0 = core 默认 1000
    initialClientName: String = "aqua_android",
    initialUdpForcePort: String = "",   // 空 = 0 = server 通告值
    initialLogLevel: Int = -1,          // -1 = 默认（Info）
    // ---- 播放窗口调优（高级页；毫秒口径，0 = core 默认值，含义见 doc/configuration.md §4）----
    initialStartupTargetMs: Int = 0,
    initialStallPeakCapMs: Int = 0,
    initialStallPeakDecayMsPerSec: Double = 0.0,
    initialStallThresholdMs: Int = PlayoutDefaults.STALL_THRESHOLD_AUTO_MS,
    initialFixedTargetMs: Int = 0,
    // 上次选中的播放预设（持久化；键名仍是 jb_preset）：非自定义时高级页滑块禁用。
    initialPlayoutPreset: PlayoutPreset = PlayoutPreset.WIFI,
    /** 自定义开关（持久化；键名仍是 jb_custom）：开 = 逐项微调，关 = 只用预设。 */
    initialPlayoutCustom: Boolean = false,
    initialAutoReconnect: Boolean = false,
    initialKeepScreenOn: Boolean = false,
    initialAllowSimultaneousPlayback: Boolean = false,
    initialPlaybackLowLatency: Boolean = true,
    private val onConnected: (AquaController) -> Unit = {},
) {
    private var client: AquaClient? = null

    // ---- 可编辑配置（首页 + 高级）----
    var rpcIp by mutableStateOf(initialServerIp)
    var rpcPort by mutableStateOf("50051")
    var heartbeatHandshakeIntervalMs by mutableIntStateOf(initialHeartbeatHandshakeIntervalMs)
    var clientName by mutableStateOf(initialClientName)

    /** "恢复默认值"回填的名字：构造时传入的初始值（新装机 = 设备名）。
     *  刻意不用字面量 "aqua_android" —— 那是 native 的兜底名，不是 App 默认名。 */
    private val factoryClientName: String = initialClientName

    /** UDP 端口覆盖（CLI --udp-port-override）：空/0 = server 通告值；NAT/端口映射用。 */
    var udpForcePort by mutableStateOf(initialUdpForcePort)

    /** 日志级别（CLI --log-level）：-1 = 默认（Info）；0..5 = Trace..Fatal。 */
    var logLevel by mutableIntStateOf(initialLogLevel)

    // ---- 播放窗口调优（高级页；毫秒口径；0 = core 默认值）----
    // 这些都是**连接属性**（播放窗口构造时确定），改动在下次连接生效。
    /** 缓冲容量（0 = core 默认 110 ms）：水位能涨到多高的硬上限，不等于实际延迟。 */
    var capacityMs by mutableIntStateOf(initialCapacityMs)

    /** 起步 target 抬升（0 = core 默认 11 ms）：只影响开播，不是运行期硬下限。 */
    var startupTargetMs by mutableIntStateOf(initialStartupTargetMs)

    /** 断流应对上限（0 = core 默认 44 ms）：一次孤立大 stall 最多把 target 推多高。 */
    var stallPeakCapMs by mutableIntStateOf(initialStallPeakCapMs)

    /** 断流记忆衰减（0 = core 默认 20 ms/s）：峰值记多久；调小 = 记得久但延迟回落慢。 */
    var stallPeakDecayMsPerSec by mutableDoubleStateOf(initialStallPeakDecayMsPerSec)

    /** 断流判定门槛（-1 = auto，0 = 关检测，>0 = 精确毫秒门）：超过即判为断流。 */
    var stallThresholdMs by mutableIntStateOf(initialStallThresholdMs)

    /** 固定 target（0 = 自适应）；>0 关闭全部自适应评估，必须小于容量 − 20 ms。 */
    var fixedTargetMs by mutableIntStateOf(initialFixedTargetMs)

    /**
     * 当前选中的播放预设（[PlayoutPreset]）。它是**显式事实**而不是反推结果：
     * [playoutCustom] 关闭时高级页滑块禁用（要改就先打开自定义开关），这样预设
     * 滑块与说明文字都不会随下面的拖动来回变（界面跳动）。
     */
    var playoutPreset by mutableStateOf(initialPlayoutPreset)

    /**
     * 自定义开关：开 = 下面 6 个播放滑块可动、预设滑块锁定；
     * 关 = 只能拖预设滑块，下面的高级滑块由预设整体赋值（不跟随滑动）。
     */
    var playoutCustom by mutableStateOf(initialPlayoutCustom)

    /** 高级页的播放滑块是否可动：只有自定义开关打开时允许逐项微调。 */
    val playoutSlidersEnabled: Boolean get() = playoutCustom

    init {
        // 预设是权威：非自定义模式下参数必须等于所选预设。这修掉两个长期错位：
        // - 首次启动 / 未连接过（没有持久化调优值）：字段全 0，界面却写着「Wi-Fi」；
        // - 持久化值来自旧槽口径：迁移后落到 core 默认，与预设标签对不上。
        // 自定义模式保留调用方传入的（已迁移的）值，逐项以 0 = core 默认。
        if (!playoutCustom) {
            seedPlayoutFromPreset(playoutPreset)
        }
    }

    /**
     * 稳态心跳周期（ms）：association 建立后固定 1000 ms，镜像 core 的
     * `aqua::config::HEARTBEAT_INTERVAL`（udp_config.h）。**握手间隔旋钮不参与**——
     * 它只在建连前生效（udp_client.cpp 按 phase 切换节奏），所以主页「距上次 ACK」
     * 的分母必须用它，而不是用户设的握手间隔（否则相位量会被读成"间隔变了"）。
     */
    val steadyHeartbeatIntervalMs: Int
        get() = CORE_HEARTBEAT_INTERVAL_MS

    /** 拖动任一播放滑块 → 组合不再等于任何预设，打开自定义（同时解锁滑块）。 */
    fun markPlayoutCustom() {
        if (!playoutCustom) {
            playoutCustom = true
        }
    }

    /**
     * 自定义开关（高级页「自定义配置」）。
     *
     * 关闭时必须回到预设整组值：只翻转布尔会让界面说「Wi-Fi 预设」、实际仍是
     * 上一组自定义数值 —— 与首次启动的错位是同一类问题。
     */
    fun setPlayoutCustomEnabled(enabled: Boolean) {
        if (enabled == playoutCustom) return
        if (enabled) {
            playoutCustom = true
            return
        }
        playoutCustom = false
        seedPlayoutFromPreset(playoutPreset)
        appendLog("已切回预设「${playoutPreset.label}」（下次连接生效）")
    }

    /**
     * 设「起步目标」并同步「缓冲容量」：两者绑定，比例 1:2（不是 1:1）。
     *
     * 为什么必须绑：起步 target 在连接期会被 `capacity × 2/3` 的**起步上限**钳制
     * （运行期上限是 T_max = capacity − ceil(20ms/ptime)，与 2/3 无关）；容量不跟着涨，
     * 起步目标会被悄悄夹到 2/3 容量上——滑块拖上去了、实际没生效，这是最迷惑人的一种
     * 失败。取 2 倍是留出余量：起步目标 = 容量的 1/2，起步上限 = 容量的 2/3，中间还有
     * 一段自适应空间；同时起步目标不会顶到起步上限上去。
     */
    fun updateStartupTargetMs(value: Int) {
        markPlayoutCustom()
        val startup = value.coerceIn(0, MAX_STARTUP_TARGET_MS)
        startupTargetMs = startup
        val wanted = (startup * 2).coerceAtLeast(CORE_MIN_CAPACITY_MS)
        // 比对用**解包后**的有效容量：capacityMs == 0（= core 默认 110 ms）时，
        // 直接拿 0 去比会让 `wanted > 0` 恒成立，把"跟随 core 默认"覆写成 wanted——
        // 用户每碰一次本滑块，容量就被偷偷改小。
        if (wanted > effectiveCapacityMs()) {
            capacityMs = wanted
        }
    }

    /**
     * 设「缓冲容量」：反向夹住起步目标（≤ 容量的一半），并把固定目标压到
     * 容量 − 20 ms 以下（Core 的固定 target 校验是严格小于 T_max）。
     */
    fun updateCapacityMs(value: Int) {
        markPlayoutCustom()
        // 1..14 ms 在默认格式（3.6458 ms/槽）下会被 core 换算成 <4 槽而拒绝启动
        // （实际下界随会话 ptime 变，见 doc/android.md §7）。比 15 ms 小的显式值
        // 在常见 ptime 上没有合法的低延迟语义。
        val capacity = if (value in 1 until CORE_MIN_CAPACITY_MS) CORE_MIN_CAPACITY_MS else value
        capacityMs = capacity
        // 0 = core 默认 110 ms：夹取用**解包后**的容量，否则容量归零会把起步目标
        // 和固定目标一起冲到 0（旧实现同样用解包值做反向夹）。
        val effective = PlayoutDefaults.effectiveCapacityMs(capacity)
        val allowedStartup = effective / 2
        if (startupTargetMs > allowedStartup) {
            startupTargetMs = allowedStartup
        }
        val maxFixed = (effective - CORE_TARGET_HEADROOM_MS - 1).coerceAtLeast(0)
        if (fixedTargetMs > maxFixed) {
            fixedTargetMs = maxFixed
        }
    }

    /**
     * 设「固定目标」（0 = 自适应）。固定 target 必须严格小于 capacity − 20 ms；
     * 容量不够时先抬高容量，而不是让 core 在 start() 前拒绝整次连接。
     */
    fun updateFixedTargetMs(value: Int) {
        markPlayoutCustom()
        val fixed = value.coerceIn(0, MAX_FIXED_TARGET_MS)
        val neededCapacity = fixed + CORE_TARGET_HEADROOM_MS + 1
        if (fixed > 0 && neededCapacity > effectiveCapacityMs()) {
            capacityMs = neededCapacity
        }
        fixedTargetMs = fixed
    }

    /**
     * `capacityMs` 解包：`0` 是"跟随 core 默认 110 ms"的哨兵（C API 契约，UI 上也这么标）。
     * **任何比较/展示都必须先解包** —— 拿裸 0 去比大小会让 `wanted > 0` 恒成立。
     */
    private fun effectiveCapacityMs(): Int = PlayoutDefaults.effectiveCapacityMs(capacityMs)

    // ---- 设置（MainActivity 在 onStop 持久化）----
    var autoReconnect by mutableStateOf(initialAutoReconnect)
    var keepScreenOn by mutableStateOf(initialKeepScreenOn)
    var allowSimultaneousPlayback by mutableStateOf(initialAllowSimultaneousPlayback)

    /** AAudio 播放低延迟模式：下一次创建播放流时生效。默认开启。 */
    var playbackLowLatency by mutableStateOf(initialPlaybackLowLatency)

    // ---- 运行时状态（由 poll() 刷新；connecting/reconnecting 由连接路径维护）----
    var state by mutableStateOf(AquaRuntimeState.CREATED)
        private set
    var isRunning by mutableStateOf(false)
        private set

    /** 后台连接进行中（用户点击或自动重连）。 */
    var connecting by mutableStateOf(false)
        private set

    /** 后台停止进行中（native stop 含 join IO 线程，点击断开后置位）。 */
    var stopping by mutableStateOf(false)
        private set

    /** 本次连接由自动重连发起（横幅区分"连接中"与"自动重连中"）。 */
    var reconnecting by mutableStateOf(false)
        private set
    var lastError by mutableStateOf("")
        private set
    var diagnostics by mutableStateOf<AquaDiagnostics?>(null)
        private set

    /** 计数器每秒速率（相邻两次诊断差分算出，见 [RateSampler]）。
     *  null = 尚无可对比的采样（首拍 / 已停止）。 */
    var rates by mutableStateOf<AquaRates?>(null)
        private set
    var connectResult by mutableStateOf<AquaConnectResult?>(null)
        private set

    // ---- 播放设备路由（doc/devices_and_switching.md §3 + §5）----
    // 设备事件只做转发：快照经 nativeNotifyDevicesChanged 推给 core，
    // 跟随 / 回退 / 自动切回的全部决策在 core 完成（Kotlin 无路由策略）。
    /** 可选输出设备列表（AudioDeviceMonitor 推送；弹层数据源）。 */
    var playbackDevices by mutableStateOf<List<android.media.AudioDeviceInfo>>(emptyList())

    /** 请求设备 id（"android:N"；PreferredDevice 时非空）。 */
    var requestedPlaybackDeviceId by mutableStateOf("")
        private set

    /** 实际输出设备 id 回读（"android:N"；空 = 未知）。 */
    var streamPlaybackDeviceId by mutableStateOf("")
        private set

    /** 起步目标播放设备（首流初始化前选定）：Android 音频设备 id，
     *  [FOLLOW_SYSTEM_DEVICE_ID] = 未指定（跟随系统起步）。
     *  未连接时在设备弹层选择写入；connect() 快照传入 native，首流直接
     *  在该设备打开（起步路由 = PreferredDevice；
     *  设备失效时首流回退系统默认）。连接后该值仅作历史记录，当前路由
     *  以诊断 requestedPlaybackDeviceId 为准。 */
    var pendingPlaybackDeviceId by mutableIntStateOf(FOLLOW_SYSTEM_DEVICE_ID)

    /** 切换降级提示（横幅；自动过期清除）。 */
    var switchNotice by mutableStateOf<String?>(null)
        private set

    /** 会话时长（ms）：进入播放起累计，停止后冻结；未播放过为 null。 */
    var sessionDurationMs by mutableStateOf<Long?>(null)
        private set

    /** 本次连接是否曾进入播放态（connect() 时重置）。 */
    private var hasEverPlayed = false

    /** 用户主动断开标志：poll() 的自动重连据此跳过；connect 任务据此放弃/中止。 */
    @Volatile
    private var userDisconnected = false

    /** native 生命周期串行执行器：C API 契约要求 create/start/stop/destroy
     *  串行调用；poll 的 native 读也入队，避免与 destroy 并发（UAF）。 */
    private val lifecycleExecutor: ExecutorService =
        Executors.newSingleThreadExecutor { r ->
            Thread(r, "aqua-lifecycle").apply { isDaemon = true }
        }

    /** destroy() 之后不再接受新任务（否则抛 RejectedExecutionException）。 */
    @Volatile
    private var destroyed = false

    /** 提交 native 任务：destroy 之后静默丢弃（Activity 正在销毁，无意义）。 */
    private fun submit(block: () -> Unit) {
        if (destroyed) return
        try {
            lifecycleExecutor.execute(block)
        } catch (e: java.util.concurrent.RejectedExecutionException) {
            // 执行器已关闭：任务丢弃（句柄已释放，无后续动作需要执行）。
        }
    }

    /** poll 合并标志：executor 忙（如 3s 阻塞 start）时跳过堆积的 poll 提交。 */
    private val pollPending = AtomicBoolean(false)

    /** 主线程调度：自动重连从 executor 线程发起时，connect() 必须回主线程执行
     *  （onConnectRequested 会触碰 Activity Result API；参数快照读 Compose 状态）。 */
    private val mainHandler = Handler(Looper.getMainLooper())

    /**
     * Compose 快照状态（mutableStateOf / mutableStateListOf）只允许主线程写入：
     * 后台线程写入会破坏快照一致性（丢失更新或抛并发异常）。native 调用留在
     * [lifecycleExecutor]，所有状态落地都经本方法转发回主线程；已在主线程时
     * 直接执行，避免无谓的 post。
     */
    private fun onMain(block: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            block()
        } else {
            mainHandler.post(block)
        }
    }

    /** 异常停止检出时刻（elapsedRealtime；0 = 无）：停止期可见 + 重连退避基准。 */
    private var stopDetectedAtMs = 0L

    /** 本次会话进入播放态的时刻（elapsedRealtime；0 = 未播放过）。 */
    private var sessionStartMs = 0L

    // ---- 播放设备切换内部状态 ----
    /** 上次 poll 观察到的切换结果（变化检测驱动降级横幅）。 */
    private var lastSwitchOutcome: AquaSwitchOutcome? = null
    private var lastSwitchError: AquaAudioError? = null

    /**
     * 显式切换（setPlaybackDevice）已经提示过：下一次诊断里"实际设备 id 变化"
     * 或"事务序号递增"要静默吸收一次，否则同一件事会连着弹两次（横幅 + 落点
     * 检测）。核心判据是**事务序号**（[AquaDiagnostics.switchSeq]）：outcome
     * 与 error 会重复（pin 蓝牙 / 蓝牙断开回落都可能是 Switched + None），
     * 只有序号能判定"又切了一次"；设备 id 在部分平台回读为空，只作为辅助。
     */
    private var absorbNextDeviceChange = false

    /** 上次观察到的切换事务序号；-1 = 尚未观察（首拍不提示）。 */
    private var lastSwitchSeq = -1
    private var switchNoticeShownAtMs = 0L

    /** 上次观察到的音频错误事件纪元（epoch 变化检测新错误与"已恢复"）。 */
    private var lastAudioErrorEpoch = -1L

    /** 播放中是否有未恢复的音频错误（恢复日志的条件判定）。 */
    private var playbackErrorActive = false

    /** 自动重连处于激活状态（开关开 + 会话非用户主动断开）。 */
    val autoReconnectActive: Boolean
        get() = autoReconnect && !userDisconnected

    /** 首次连接未成功即停止：视为连接失败而非"已停止"（用于状态横幅）。
     *  create 失败时 handle=0、state 停在 CREATED，也计入（否则横幅误显"未连接"）。 */
    val connectionFailed: Boolean
        get() = connectAttempted && !hasEverPlayed && !connecting && !stopping &&
                (state == AquaRuntimeState.STOPPED || state == AquaRuntimeState.CREATED)

    /** 是否发起过连接（连接失败判定用；横幅"连接失败"需至少尝试过一次）。 */
    private var connectAttempted = false

    // ---- 简要日志（App 事件）----
    val log = mutableStateListOf<String>()

    /** 连接前置动作（MainActivity 注入）：请求通知授权、启动前台服务。 */
    var onConnectRequested: (() -> Unit)? = null

    /**
     * 连接（后台线程）：释放旧句柄 → 新建（配置快照）→ start()。
     * 立即返回：connecting=true + STARTING 由调用方即时看到，native 阻塞
     * 不再冻结 UI。重入保护：运行中或连接中忽略。
     *
     * @param reconnect 自动重连发起（true）：横幅显示"自动重连中"；
     *                  用户点击传 false，横幅显示"连接中"。
     */
    fun connect(reconnect: Boolean = false) {
        // destroy() 之后 lifecycleExecutor 已关闭：若继续走下去，下面的 connecting=true /
        // state=STARTING 会写死在"连接中"（submit 会把连接任务静默丢弃）。
        if (destroyed || isRunning || connecting || stopping) return

        // ---- 参数前置校验（core 对非法配置只写日志、不设 AudioError，
        // ---- 若不提前拒绝，App 只能兜底显示"无法连接服务器"，无法反馈真实原因）。
        if (capacityMs in 1 until CORE_MIN_CAPACITY_MS) {
            val msg =
                "参数无效：缓冲容量 $capacityMs ms 低于最小值 $CORE_MIN_CAPACITY_MS ms（0 = 默认 110 ms）"
            lastError = msg
            connectAttempted = true // 横幅显示"连接失败" + 具体原因
            appendLog(msg)
            return
        }
        val effectiveCapacity = effectiveCapacityMs()
        val effectiveStartup = PlayoutDefaults.effectiveStartupTargetMs(startupTargetMs)
        val effectiveFixed = PlayoutDefaults.effectiveFixedTargetMs(fixedTargetMs)
        // 固定 target 必须严格小于 T_max = capacity − 20 ms（core 在 start() 前
        // 拒绝，不静默钳制）。UI 的 updateFixedTargetMs 已保证，这里兜持久化坏值。
        val targetMaxMs = effectiveCapacity - CORE_TARGET_HEADROOM_MS
        if (effectiveFixed > 0 && effectiveFixed >= targetMaxMs) {
            val msg = "参数无效：固定目标 $effectiveFixed ms 必须小于容量减 " +
                "$CORE_TARGET_HEADROOM_MS ms（= $targetMaxMs ms）"
            lastError = msg
            connectAttempted = true
            appendLog(msg)
            return
        }
        // 软告警（不阻断）：起步目标高于容量会被 core 钳到容量，起步直接顶满环、
        // 毫无抖动余量——几乎必然是填错了数量级。
        if (effectiveStartup > effectiveCapacity) {
            appendLog(
                "提示：起步目标 $effectiveStartup ms 超过缓冲容量 $effectiveCapacity ms，" +
                    "会被钳到容量并顶满缓冲",
            )
        }
        if (effectiveFixed > 0 && effectiveStartup > 0) {
            appendLog("提示：固定目标模式下「起步目标」不参与（开播直接按固定目标）")
        }
        onConnectRequested?.invoke()

        connecting = true
        reconnecting = reconnect
        connectAttempted = true
        // 主线程同步清除断开标志：此后若置位必是"本次连接期间用户点了断开"，
        // connect 任务据此放弃（排队期）或启动后立即停止（start 完成后）。
        userDisconnected = false
        stopDetectedAtMs = 0L // 进入新会话，清除停止检出
        sessionStartMs = 0L   // 会话时长重新起算
        sessionDurationMs = null
        rates = null
        rateSampler.reset() // 新会话计数器从 0 起算，旧基准不能再用
        state = AquaRuntimeState.STARTING // 即时反馈：状态横幅显示"连接中"
        appendLog(
            if (reconnect) "自动重连 ${rpcIp.trim()}" else "连接 ${
                formatHostPort(
                    rpcIp.trim(),
                    rpcPort.toIntOrNull() ?: 50051
                )
            }",
        )
        if (pendingPlaybackDeviceId != FOLLOW_SYSTEM_DEVICE_ID) {
            appendLog("起步播放设备：android:$pendingPlaybackDeviceId（首流直开，失效回退系统默认）")
        }
        // 播放参数快照（毫秒口径：0 已解析成 core 默认；断流门槛 -1 = auto）。
        val decayText = String.format(
            Locale.US,
            "%.1f",
            PlayoutDefaults.effectiveStallPeakDecayMsPerSec(stallPeakDecayMsPerSec),
        )
        appendLog(
            "播放参数：容量 $effectiveCapacity ms / 起步 $effectiveStartup ms / " +
                (if (effectiveFixed > 0) "固定 $effectiveFixed ms" else "自适应") +
                " / 断流上限 ${PlayoutDefaults.effectiveStallPeakCapMs(stallPeakCapMs)} ms / " +
                "衰减 $decayText ms/s / " +
                "门槛 ${stallThresholdText(PlayoutDefaults.effectiveStallThresholdMs(stallThresholdMs))}",
        )

        // 连接参数快照在主线程捕获（Compose 状态不跨线程读取）。
        val newClient = AquaClient(
            rpcIp = rpcIp.trim().ifBlank { "127.0.0.1" },
            rpcPort = rpcPort.toIntOrNull()?.takeIf { it in 1..65535 } ?: 50051,
            clientName = clientName.trim().ifBlank { "aqua_android" },
            capacityMs = capacityMs,
            heartbeatHandshakeIntervalMs = heartbeatHandshakeIntervalMs,
            playbackFramesPerBuffer = 0, // backend 自适应（设计决议）
            udpForcePort = udpForcePort.trim().toIntOrNull()
                ?.takeIf { it in 1..65535 } ?: 0, // 0 = server 通告；非法输入同 0
            logLevel = logLevel,         // -1 = 保持进程当前级别（不是"回默认"：显式级别才生效）
            playbackLowLatency = playbackLowLatency,
            playbackPreferCurrent = false, // 路由起步：跟随系统（除非起步指定设备）；自动切换开关已移除
            initialPlaybackDeviceId = pendingPlaybackDeviceId, // 起步目标设备（-1 = 未指定）
            startupTargetMs = startupTargetMs,
            stallPeakCapMs = stallPeakCapMs,
            stallPeakDecayMsPerSec = stallPeakDecayMsPerSec,
            stallThresholdMs = stallThresholdMs,
            fixedTargetMs = fixedTargetMs,
        )

        // 会话级记账回主线程：hasEverPlayed 由 poll 的主线程分支置位，
        // 这里重置也必须同线程，避免跨线程读写。
        hasEverPlayed = false

        submit {
            try {
                // 排队期间用户已点断开：放弃本次连接（否则会话凭空播放）。
                if (userDisconnected) {
                    appendLog("连接已取消")
                    return@submit
                }
                releaseClient() // 释放旧句柄（destroy 含 stop+join，一并串行化）
                client = newClient

                val rc = newClient.connect()
                if (rc != AquaClient.STATUS_OK) {
                    // 失败原因（老版行为：让用户看到具体错误）：
                    // C API 错误名只覆盖 AudioError，gRPC 层失败兜底为网络文案。
                    // create 返回 0 是**播放参数被拒**（v2 负载/数值校验），不是网络
                    // 问题——说清楚，避免用户反复改服务器地址。
                    val err = newClient.lastAudioError()
                    val message = when {
                        rc == AquaClient.STATUS_CREATE_FAILED ->
                            "播放参数被 native 拒绝（详见 logcat tag aqua）"
                        err != AquaAudioError.NONE -> err.label
                        else -> "无法连接服务器 ${formatHostPort(newClient.rpcIp, newClient.rpcPort)}"
                    }
                    onMain {
                        lastError = message
                        appendLog("start → rc=$rc")
                        appendLog("连接失败: $message")
                    }
                } else if (userDisconnected) {
                    // start 阻塞期间用户点了断开：立即停掉刚建立的会话。
                    newClient.stop()
                    appendLog("连接已被取消")
                } else {
                    // 新会话基线重播种：监视器进程级常驻，连接前快照已丢，
                    // 此处重推全集，首个真事件不再被当基线吞掉。
                    val resync = lastFullDeviceIds.copyOf()
                    if (resync.isNotEmpty()) {
                        newClient.notifyDevicesChanged(resync)
                    }
                    onMain {
                        lastError = "" // 新会话开始：清掉上一次连接失败留下的错误信息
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

    /** 断开（后台线程执行 native stop，非阻塞返回）。
     *  沿用老版句柄模型：stop 后句柄保留（state()→STOPPED，audioFormat 等
     *  查询仍可用，数据不残留不冻结），下次 connect() 时释放重建。
     *  立即置 isRunning=false：poll() 继续从句柄读取 STOPPED 状态落地。 */
    fun disconnect() {
        if (!isRunning && !connecting && !stopping) return
        userDisconnected = true
        stopping = true
        appendLog("断开连接")
        isRunning = false
        submit {
            try {
                // 执行时读当前句柄（排队期间 connect 任务可能已换新句柄；
                // stop 幂等，与 connect 任务内的取消停止重叠无害）。
                client?.stop() // stop 含 join 内部 IO 线程 + gRPC disconnect，一并串行化
            } finally {
                onMain { stopping = false }
            }
        }
    }

    /** 轮询：拉取状态 / 错误 / 诊断；状态迁移写入日志；终态时按设置自动重连。
     *  native 读入队（与生命周期串行，避免查询已销毁句柄）；executor 忙时
     *  合并提交，不堆积。 */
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

    // ---- 播放设备路由（doc/devices_and_switching.md §3 + §5）----

    /** 最近一次全集快照 id（未过滤；core 存在性判断用）。主线程写，
     *  lifecycleExecutor 读；连接成功后重推一次作新会话基线（监视器是进程级，
     *  App 启动时推的那份基线在 client=null 时被丢掉，否则连接后首个事件会被
     *  当基线吞掉）。 */
    @Volatile
    private var lastFullDeviceIds: IntArray = IntArray(0)

    /** AudioDeviceMonitor 推送设备列表（主线程调用）：弹层只留白名单，
     *  推给 core 的是未过滤 sink 全集（存在性判断用，见 AudioDeviceMonitor）。
     *  core 内部合并去抖 + 全部路由决策。 */
    fun updatePlaybackDevices(devices: List<android.media.AudioDeviceInfo>) {
        playbackDevices = devices.filter { AudioDeviceMonitor.isSelectableOutput(it) }
        val ids = IntArray(devices.size) { devices[it].id }
        lastFullDeviceIds = ids.copyOf()
        submit {
            client?.notifyDevicesChanged(ids)
        }
    }

    /**
     * 显式切换播放设备（弹层选择 / 自动跟随系统）。经 lifecycleExecutor
     * 与生命周期串行；结果写入日志与降级横幅。
     * @param deviceId Android 音频设备 id；[FOLLOW_SYSTEM_DEVICE_ID] = 跟随系统。
     * @param userInitiated 用户主动选择（横幅文案区分"已切换"与静默跟随）。
     */
    fun setPlaybackDevice(deviceId: Int, userInitiated: Boolean = true) {
        if (!isRunning) return
        submit {
            val c = client ?: return@submit
            val rc = c.setPlaybackDevice(deviceId)
            if (rc != AquaClient.STATUS_OK) {
                appendLog("切换播放设备失败（rc=$rc）")
                return@submit
            }
            // 同线程紧读诊断：切换事务同步完成，outcome 即本次结果。
            val diag = c.diagnostics()
            val outcome = diag?.switchOutcome
            // 状态落地（含提示横幅）回主线程：快照状态禁止后台写。
            onMain {
                // 同步锁存检测基准：本次显式切换已被此处处理，poll 的
                // detectSwitchDegradation 不再重复播报；设备 id 的落点变化
                // 也吸收一次（同一件事不弹两次）。
                lastSwitchOutcome = outcome
                lastSwitchError = diag?.switchError
                diag?.switchSeq?.let { lastSwitchSeq = it } // 序号锁存：本次已提示
                absorbNextDeviceChange = true
                appendLog(
                    if (userInitiated) "播放设备切换：${outcome?.label ?: "未知"}"
                    else "自动跟随系统输出：${outcome?.label ?: "未知"}",
                )
                when (outcome) {
                    AquaSwitchOutcome.SWITCHED ->
                        if (userInitiated) showSwitchNotice("已切换播放设备")

                    AquaSwitchOutcome.ROLLED_BACK ->
                        showSwitchNotice("切换失败，已恢复原设备")

                    AquaSwitchOutcome.FELL_BACK_TO_SYSTEM ->
                        showSwitchNotice("目标设备不可用，已回退系统输出")

                    else -> {}
                }
            }
        }
    }

    /**
     * 诊断侧切换结果检测：outcome 相对上次观察发生变化时提示。
     * 覆盖不经 setPlaybackDevice 路径的事务：错误驱动恢复、设备事件
     * 驱动的跟随 / 回退 / 钉住设备自动切回。
     *
     * @return 本拍是否已弹出提示（调用方据此避免与"设备落点变化"重复提示）。
     */
    private fun detectSwitchDegradation(d: AquaDiagnostics): Boolean {
        // 判据 1（主）：切换事务序号递增 —— 每笔事务必变，不会被重复的结果枚举吞掉。
        val seqChanged = lastSwitchSeq >= 0 && d.switchSeq != lastSwitchSeq
        lastSwitchSeq = d.switchSeq
        // 结果枚举同步更新（显式切换路径会预置它们做锁存；此处只用于保持
        // 基准最新，判据本身不依赖它）。
        lastSwitchOutcome = d.switchOutcome
        lastSwitchError = d.switchError
        if (!isRunning) return false
        if (!seqChanged) return false
        return when (d.switchOutcome) {
            // 非显式路径的 Switched：自动切回钉住设备 / 跟随新设备 / 恢复重开。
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
            // Fatal：候选链耗尽，core 会停掉整条会话。必须说清楚"为什么断了"，
            // 否则用户只看到一个莫名的"已断开"。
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

    /**
     * 轮询的 native 读部分（lifecycleExecutor 线程）：只做跨 C API 的只读采样，
     * 不触碰任何 Compose 状态。读到的数据打包成快照，交给 [applyPoll] 在
     * 主线程落地——快照状态（mutableStateOf / mutableStateListOf）不允许
     * 后台线程写入，记账字段也一并收敛到主线程，消除跨线程读写。
     */
    private fun pollLocked() {
        val c = client ?: return
        val s = c.state()

        // 停止原因必须在句柄被下一次 connect() 释放前读到（native 侧读）。
        val stopReason = if (s == AquaRuntimeState.STOPPED && !userDisconnected) {
            stopReasonOf(c)
        } else {
            null
        }
        // 错误通道每 tick 都要读（epoch 变化必须当拍可见，不能等诊断节流）；
        // 两次 native 读都是廉价的原子读，不随诊断节流。
        val epoch = c.audioErrorEpoch()
        val audioError = c.lastAudioError()
        // 诊断/连接结果每 POLL_TICKS_PER_DIAG（500ms×2=1s）刷新一次：
        // 计数器类指标跳变过快，无观察价值。
        val refreshDiag = ++pollTickCount >= POLL_TICKS_PER_DIAG
        if (refreshDiag) pollTickCount = 0
        val diag = if (refreshDiag) c.diagnostics() else null
        val conn = if (refreshDiag) c.connectResult() else null
        val deviceIds = if (refreshDiag) c.playbackDeviceIds() else null

        onMain {
            applyPoll(s, stopReason, epoch, audioError, diag, conn, deviceIds)
        }
    }

    /** 轮询的主线程部分：状态迁移、提示、自动重连判定（见 [pollLocked]）。 */
    private fun applyPoll(
        s: AquaRuntimeState,
        stopReason: String?,
        epoch: Long,
        audioError: AquaAudioError,
        d: AquaDiagnostics?,
        conn: AquaConnectResult?,
        deviceIds: Pair<String, String>?,
    ) {
        val now = android.os.SystemClock.elapsedRealtime()

        // 切换降级横幅过期清除。
        if (switchNotice != null && now - switchNoticeShownAtMs > SWITCH_NOTICE_MS) {
            switchNotice = null
        }

        if (s != state) {
            state = s
            appendLog("状态: ${s.label}")
            if (s == AquaRuntimeState.RUNNING) {
                hasEverPlayed = true
                if (sessionStartMs == 0L) {
                    sessionStartMs = now
                }
                onConnected(this)
            }
            if (s == AquaRuntimeState.STOPPED && !userDisconnected) {
                // 异常停止（用户没点断开）：记录检出时刻，进入可见的停止期。
                stopDetectedAtMs = now
                if (!stopReason.isNullOrEmpty() && hasEverPlayed) {
                    lastError = stopReason
                    appendLog("错误: $stopReason")
                }
            }
        }

        val running = s == AquaRuntimeState.RUNNING || s == AquaRuntimeState.DEGRADED
        // stopping 期间不回翻 isRunning：poll 状态快照滞后于后台 stop，避免按钮闪回。
        if (running != isRunning && !stopping) {
            isRunning = running
        }
        if (running && sessionStartMs != 0L) {
            sessionDurationMs = now - sessionStartMs
        }

        // 自动重连（UI 层实现，core 契约"终态即停"）：
        // 播放异常停止 → 停止期（横幅"已停止"）→ 开关开启 → 到期后台重连。
        // RECONNECT_DELAY_MS 统一快/慢失败的退避节奏，且保证"已停止"可见。
        if (s == AquaRuntimeState.STOPPED && autoReconnectActive && !connecting
            && stopDetectedAtMs != 0L && now - stopDetectedAtMs >= RECONNECT_DELAY_MS
        ) {
            stopDetectedAtMs = 0L
            // 本就在主线程（Activity Result API + Compose 快照均要求）：
            // connect 内部再把 native 活派回 executor。
            connect(reconnect = true)
        }

        // 已停止：连接结果与诊断全部清空（主页卡片回落 "—"/占位，不残留旧值）。
        if (s == AquaRuntimeState.STOPPED) {
            connectResult = null
            diagnostics = null
            rates = null
            rateSampler.reset()
            requestedPlaybackDeviceId = ""
            streamPlaybackDeviceId = ""
            switchNotice = null
            lastSwitchOutcome = null
            lastSwitchError = null
            lastSwitchSeq = -1
            absorbNextDeviceChange = false
            lastAudioErrorEpoch = -1L
            playbackErrorActive = false
            return
        }

        // 播放中的音频错误（错误通道：epoch 变化检测新错误与"已恢复"）。
        // core 语义：恢复成功即清零。播放中的错误由 core 自动恢复（切换/
        // 回退），只弹出瞬时提示（与"已切换播放设备"同款横幅），不锁存
        // 进状态横幅；致命错误随 STOPPED 由 stopReasonOf 显示。
        if (epoch != lastAudioErrorEpoch) {
            lastAudioErrorEpoch = epoch
            val err = audioError
            if (err != AquaAudioError.NONE) {
                playbackErrorActive = true
                showSwitchNotice(err.label)
                appendLog("错误: ${err.label}")
            } else if (playbackErrorActive) {
                playbackErrorActive = false
                appendLog("音频错误已恢复")
            }
        }

        if (d != null) {
            diagnostics = d
            // 速率在同一次采样处差分（本方法只在拿到新诊断时才会收到非 null 的 d）。
            rates = rateSampler.sample(d, now)
            connectResult = conn
            // 错误驱动的切换（设备拔出 / 自动回落等）不经 setPlaybackDevice 路径，
            // 经诊断的 outcome 变化检测降级并提示；返回"本拍是否已提示"。
            val notified = detectSwitchDegradation(d)
            deviceIds?.let { (requested, stream) ->
                requestedPlaybackDeviceId = requested
                // 实际输出设备落点变化 = 一次"无声"切换（典型：蓝牙断开后自动
                // 回落到扬声器）。这类切换的 outcome 常常与上一次相同（都是
                // Switched），outcome 变化检测会把它整个吞掉——这是长期存在的
                // 老问题。故以**设备落点**为判据补一次提示。
                val changed = streamPlaybackDeviceId.isNotEmpty() && stream.isNotEmpty()
                        && stream != streamPlaybackDeviceId
                if (changed && !notified && !absorbNextDeviceChange && isRunning) {
                    showSwitchNotice("播放设备已切换")
                    appendLog("播放设备已切换: $streamPlaybackDeviceId -> $stream")
                }
                streamPlaybackDeviceId = stream
            }
            // 显式切换后第一次诊断采样即消耗吸收标志（无论落点变没变）：回滚原设备/
            // 同设备切换本就无落点变化，若等 changed 才清，标志残留会吞掉下一次真实变化。
            absorbNextDeviceChange = false
        }
    }

    companion object {
        /** 自动重连延迟（停止检出起算）：停止期可见 + 失败重试退避。 */
        private const val RECONNECT_DELAY_MS = 3000L

        /** 诊断刷新节流：每 N 个 poll tick（500ms）刷新一次诊断/连接结果（1s）。 */
        private const val POLL_TICKS_PER_DIAG = 2

        /** core 播放窗口容量的显式下界（毫秒）：默认格式 4 槽 ≈ 15 ms；
         *  更小的值在多数会话上会被 core 按 ptime 换算成 <4 槽而拒绝启动。 */
        private const val CORE_MIN_CAPACITY_MS = 15

        /** 固定 target / floor target 的 T_max 余量：`capacity − 20 ms`。 */
        private const val CORE_TARGET_HEADROOM_MS = 20

        /** 起步目标的 UI 上限（毫秒）；只影响开播。 */
        private const val MAX_STARTUP_TARGET_MS = 1000

        /** 固定目标的 UI 上限（毫秒）；必须小于容量 − 20 ms。 */
        private const val MAX_FIXED_TARGET_MS = 1000

        /**
         * core GRPC_MAX_CLIENT_NAME_BYTES：服务端 Connect 对 client_name 的硬上限。
         * 输入层直接限长，避免用户填了必然被拒的名字却只看到"无法连接服务器"。
         */
        const val CORE_MAX_CLIENT_NAME_BYTES = 128

        /**
         * core HEARTBEAT_INTERVAL（udp_config.h）：association 建立后的稳态心跳周期。
         * UI 没有读 core 常量的通道，只能镜像——改 core 这个值时这里必须同步。
         */
        private const val CORE_HEARTBEAT_INTERVAL_MS = 1000

        /** 切换降级横幅显示时长。 */
        private const val SWITCH_NOTICE_MS = 5000L

        /** setPlaybackDevice 的"跟随系统"设备 id（JNI 契约：负值 = 跟随系统）。 */
        const val FOLLOW_SYSTEM_DEVICE_ID = -1
    }

    /** poll tick 计数（诊断节流用）。 */
    private var pollTickCount = 0

    /** 计数器速率差分基准（跨会话必须重置：connect() 与 STOPPED 分支）。 */
    private val rateSampler = RateSampler()

    /** 恢复高级参数默认值。 */
    fun restoreDefaults() {
        capacityMs = 0
        heartbeatHandshakeIntervalMs = 0
        clientName = factoryClientName
        udpForcePort = ""
        logLevel = -1
        startupTargetMs = 0
        stallPeakCapMs = 0
        stallPeakDecayMsPerSec = 0.0
        stallThresholdMs = PlayoutDefaults.STALL_THRESHOLD_AUTO_MS
        fixedTargetMs = 0
        // 默认档 = 「Wi-Fi」预设（起步 26 ms / 断流上限 36 ms / 衰减 10 ms/s；
        // 容量留空跟随 core 的 110 ms ⇒ 运行期 target 上限 T_max 约 90 ms，
        // 与 ptime 相关：2/5/10 ms 包下都约 90 ms）。
        // 数值与选中态一起回该预设，避免"标签是一个档、数值是 core 全默认"的不一致。
        // applyPlayoutPreset 已顺手关掉 playoutCustom。
        //
        // 为什么出厂是「Wi-Fi」而不是「极低延迟」：默认用户群就是手机 + 家用路由器，
        // 实测日常到达空隙 p90 ≈ 24.5 ms，而极低延迟档的起步目标跟随 core 默认
        // （11 ms）、断流余量只有 15 ms —— 盖不住 p90，默认态会先听到掩盖与欠载。
        // 纯净局域网（有线 / 机房直连）用户往左拖一档即得那个档：梯度单调，
        // 越往左起步目标与上限都只会更低。
        applyPlayoutPreset(PlayoutPreset.WIFI)
        appendLog("已恢复高级参数默认值")
    }

    /**
     * 套用延迟梯度预设（[PlayoutPreset]，值来自实测到达间隙的推荐起点）。
     * 0 = 该参数用 core 默认值。播放参数是连接属性：套用后需重新连接才生效
     * （会话中改不会打扰当前播放）。
     *
     * 套用预设即关闭 [playoutCustom]：下面的高级滑块由预设整体赋值，不再逐项可调
     * （要微调请打开高级页的「自定义配置」开关）。
     */
    fun applyPlayoutPreset(preset: PlayoutPreset) {
        playoutPreset = preset
        playoutCustom = false
        seedPlayoutFromPreset(preset)
        appendLog("套用预设「${preset.label}」（下次连接生效）")
    }

    /** 把预设整组值写入可编辑字段（不改变选中态，不写日志）。 */
    private fun seedPlayoutFromPreset(preset: PlayoutPreset) {
        capacityMs = preset.capacityMs
        startupTargetMs = preset.startupTargetMs
        stallPeakCapMs = preset.stallPeakCapMs
        stallPeakDecayMsPerSec = preset.stallPeakDecayMsPerSec
        stallThresholdMs = preset.stallThresholdMs
        fixedTargetMs = preset.fixedTargetMs
    }

    /** 断流门槛的显示文本（-1 = auto，0 = 关检测，>0 = 精确毫秒）。 */
    private fun stallThresholdText(value: Int): String = when {
        value < 0 -> "auto"
        value == 0 -> "关闭"
        else -> "$value ms"
    }

    /** 释放 native 句柄（串行队列，含隐式 stop；排在在途 connect 任务之后）。
     *  之后关闭执行器：进程内若反复重建 Controller（旋转/重建 Activity 由
     *  retainedController 复用，通常只有一次），不会累积守护线程。 */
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

    private fun releaseClient() {
        client?.destroy()
        client = null
    }

    /** 停止原因：音频错误优先，其次 Heartbeat 失败（读一次终态诊断），最后泛化描述。 */
    private fun stopReasonOf(c: AquaClient): String {
        val err = c.lastAudioError()
        if (err != AquaAudioError.NONE) return err.label
        if (c.diagnostics()?.heartbeatFailed == true) return "服务器无响应（Heartbeat 失败）"
        return "连接已中断"
    }

    /** 应用事件日志：主线程与 lifecycleExecutor 都会调用，统一回主线程写
     *  （mutableStateListOf 同样受快照状态约束）。 */
    private fun appendLog(line: String) {
        onMain {
            log.add(line)
            // 单次批量裁剪（与 `while (log.size > 500) log.removeAt(0)` 等价：每次只
            // add 一行 ⇒ 那个循环至多跑一次），意图更直白。
            if (log.size > 500) log.removeRange(0, log.size - 500)
        }
    }
}
