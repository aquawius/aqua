package com.aquawius.aqua.native

/**
 * JNI 薄桥：与 aqua_core C API (aqua_capi.h) 动态注册的 native 方法一一对应。
 *
 * M1 轮询模型（无 native -> Kotlin 回调）：Compose/Controller 周期拉取
 * state / lastError / diagnostics / connectResult。
 *
 * 契约（与 C API 头文件一致，字段顺序是 Kotlin 解码的固定契约）：
 * - nativeGetDiagnostics 返回 LongArray(AQUA_DIAGNOSTICS_FIELD_COUNT)，顺序见
 *   AquaDiagnostics.fromArray（Kotlin 侧常量：AquaDiagnostics.EXPECTED_FIELD_COUNT）；
 *   音频错误不在快照内：错误通道 = nativeGetLastAudioError +
 *   nativeGetAudioErrorEpoch（epoch 变化检测 + 恢复清零语义）。
 * - nativeGetConnectResult 返回 IntArray(7)：{sessionId, advertisedUdpPort, encoding,
 *   channels, sampleRate, frameCount, learnedUdpPort}，未连接时返回 null；
 *   advertisedUdpAddress / learnedUdpAddress 单独查询。
 * - nativeCreate 末两参数 playbackLowLatency / playbackPreferCurrent：
 *   false = NONE + SHARED / FollowSystem，true = LOW_LATENCY + SHARED / PreferCurrent。
 * - 设备路由（playback_switching_design.md §9）：
 *   nativeSetPlaybackDevice(handle, int deviceId)：-1 = 跟随系统；否则由 JNI
 *   编码为 "android:N"（Kotlin 不做字符串拼接）。结果经诊断的
 *   routeMode / switchOutcome 观察。设备 id 字符串经
 *   nativeGetPlaybackDeviceIds 查询（Array(2)：[requested, stream]，空串 = 无）。
 * - 设备集合推送（playback_switching_design.md §5）：
 *   nativeNotifyDevicesChanged(handle, IntArray)：当前可选输出设备 id 全集；
 *   core 内部 1s 合并去抖 + 全部路由决策（跟随 / 回退 / 自动切回），
 *   Kotlin 只转发快照，不做任何路由决策。
 */
object AquaNative {
    init {
        System.loadLibrary("aqua")
    }

    // ---- 生命周期 ----
    /** 创建 native client；playbackLowLatency 仅控制 Android/AAudio 的
     * performance mode，不启用 Exclusive；playbackPreferCurrent 现恒 false
     * （"自动切换播放设备"开关已移除；保留参数对齐 JNI/C API）。
     * initialDeviceId = 起步目标播放设备（首流初始化前选定）：-1 = 未指定
     * （按 playbackPreferCurrent 起步）；否则首流直接在该设备打开，起步路由
     * = PreferredDevice（覆盖 playbackPreferCurrent），设备失效时首流回退
     * 系统默认（连接不因此失败，降级经诊断 routeMode 观察）。
     *
     * minTargetSlots / stallPeakCap / stallPeakDecayMsPerSec /
     * stallThresholdPackets / underrunPenaltySlots = JB 自适应调优旋钮（与 CLI
     * 同名项一一对应，语义见 aqua_core/doc/configuration_reference.md §5.1）。
     * **0 = 采用 core 默认值**（zero-init 惯例，与其它数值参数一致）；因为 0 在
     * C API 上表示"默认"，所以 "把机制关掉" 的极值（stallPeakCap=0 关峰值项、
     * stallThreshold=0 回裸 RFC 3550、underrunPenalty=0 关反馈闭环）只在 CLI
     * 提供，App 侧不暴露 —— 产品路径不该因为"滑块拖到 0"而关掉一层保护。
     */
    external fun nativeCreate(
        rpcIp: String,
        rpcPort: Int,
        clientName: String,
        jbCapacity: Int,
        heartbeatHandshakeIntervalMs: Int,
        playbackFramesPerBuffer: Int,
        udpForcePort: Int,
        logLevel: Int,
        playbackLowLatency: Boolean,
        playbackPreferCurrent: Boolean,
        initialDeviceId: Int,
        minTargetSlots: Int,
        stallPeakCap: Double,
        stallPeakDecayMsPerSec: Double,
        stallThresholdPackets: Double,
        underrunPenaltySlots: Double,
    ): Long

    external fun nativeStart(handle: Long): Int

    external fun nativeStop(handle: Long): Int

    external fun nativeDestroy(handle: Long)

    // ---- 查询（轮询面）----
    external fun nativeGetState(handle: Long): Int

    external fun nativeGetLastAudioError(handle: Long): Int

    /** 音频错误事件纪元：错误每次变化（置位新值 / 恢复清零）递增。
     *  轮询方以 epoch 变化检测错误事件：epoch 变 + 错误非 NONE = 新错误；
     *  epoch 变 + NONE = 已恢复（清除残留显示）。 */
    external fun nativeGetAudioErrorEpoch(handle: Long): Long

    /** 最近一次错误的名称；JNI 侧 NewStringUTF 在 OOM 时会返回 null，
     *  因此按可空类型声明（调用方必须处理 null）。 */
    external fun nativeGetLastErrorName(handle: Long): String?

    /** 诊断快照 LongArray(AQUA_DIAGNOSTICS_FIELD_COUNT，当前 166)；handle 无效时返回 null。 */
    /**
     * 延迟账本（模块化诊断的独立分组）。
     *
     * 与 [nativeGetDiagnostics] 不同，**不受扁平字段数契约约束**：返回的数组自带长度
     * （`raw[0]` = 本组字段数，时间量为微秒）。加字段只改本组，不会移动其它模块的下标。
     */
    external fun nativeGetLedger(handle: Long): LongArray?

    /**
     * 运行状态分组（模块化诊断）：aw[0] = 本组字段数，与扁平数组里的同名字段暂时重复。
     */
    external fun nativeGetStateDiag(handle: Long): LongArray?

    /**
     * 输出流几何分组：aw[0] = 本组字段数；端点延迟以微秒上线。
     */
    external fun nativeGetStreamDiag(handle: Long): LongArray?

    /**
     * 网络数据面分组：aw[0] = 本组字段数；estimator 的毫秒量以微秒上线。
     */
    external fun nativeGetNetDiag(handle: Long): LongArray?

    /**
     * 抖动缓冲分组：`raw[0]` = 本组字段数；毫秒量以微秒上线，比值放大 1e6。
     */
    external fun nativeGetJbDiag(handle: Long): LongArray?

    /**
     * 播放执行分组：`raw[0]` = 本组字段数；全是计数/帧数。
     */
    external fun nativeGetPlaybackDiag(handle: Long): LongArray?

    /**
     * 抖动缓冲决策层：`raw[0]` = 本组字段数；槽数与毫秒量都放大 1000。
     */
    external fun nativeGetJcDiag(handle: Long): LongArray?

    /**
     * 存店播放分组：`raw[0]` = 本组字段数；毫秒量与槽数都放大 1000。
     */
    external fun nativeGetStoreDiag(handle: Long): LongArray?

    /** IntArray(7)：{sessionId, advertisedUdpPort, encoding, channels, sampleRate,
     *  frameCount, learnedUdpPort}；未连接时返回 null。 */
    external fun nativeGetConnectResult(handle: Long): IntArray?

    /** 服务端通告的 UDP 数据面地址（字面量）；未连接时返回 null。 */
    external fun nativeGetAdvertisedUdpAddress(handle: Long): String?

    /** 当前学到的 UDP peer 地址（HeartbeatAck 实际来源，字面量；动态值，每次有效 ACK 刷新）；
     *  未学到返回 null。 */
    external fun nativeGetLearnedUdpAddress(handle: Long): String?

    /** 库版本字符串（aqua_version()，全局，无需句柄）；JNI OOM 时可能为 null。 */
    external fun nativeGetVersion(): String?

    // ---- 播放设备切换（playback_switching_design.md §9）----
    /** 显式切换播放设备：deviceId = -1 跟随系统（FollowSystem）；否则编码为
     *  "android:N"（PreferredDevice）。同步执行完整候选链（target -> previous
     *  -> system_default），返回 0 = 事务完成（含降级成功，细节看诊断）。 */
    external fun nativeSetPlaybackDevice(handle: Long, deviceId: Int): Int

    /** 设备集合变化推送：当前可选输出设备 id 全集（AudioDeviceInfo.id）。
     *  core 内部 1s 合并去抖后按路由模式完成全部决策（跟随新设备 /
     *  活跃设备消失回退 / 钉住设备回归自动切回）；Kotlin 只转发快照。 */
    external fun nativeNotifyDevicesChanged(handle: Long, deviceIds: IntArray)

    /** 设备 id 字符串（Array(2) = [requested, stream]，"android:N" 格式；
     *  空串 = 无请求 / 未知）。 */
    external fun nativeGetPlaybackDeviceIds(handle: Long): Array<String>?
}
