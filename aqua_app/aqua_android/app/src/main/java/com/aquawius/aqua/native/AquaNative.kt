package com.aquawius.aqua.native

/**
 * JNI 薄桥：与 aqua_core C API (aqua_capi.h) 动态注册的 native 方法一一对应。
 *
 * M1 轮询模型（无 native -> Kotlin 回调）：Compose/Controller 周期拉取
 * state / lastError / diagnostics / connectResult。
 *
 * 契约（与 C API 头文件一致，字段顺序是 C 侧固定契约）：
 * - nativeGetDiagnostics 返回扁平 LongArray(AQUA_DIAGNOSTICS_FIELD_COUNT，当前 151)，
 *   顺序 = aqua_client_diagnostics_t 声明顺序。当前 App 只消费模块化分组
 *   （nativeGetStateDiag / nativeGetStreamDiag / … / nativeGetStoreDiag），
 *   不再按扁平绝对下标解码；字段数以 C 头宏为准。
 *   音频错误不在快照内：错误通道 = nativeGetLastAudioError +
 *   nativeGetAudioErrorEpoch（epoch 变化检测 + 恢复清零语义）。
 * - nativeGetConnectResult 返回 IntArray(7)：{sessionId, advertisedUdpPort, encoding,
 *   channels, sampleRate, frameCount, learnedUdpPort}，未连接时返回 null；
 *   advertisedUdpAddress / learnedUdpAddress 单独查询。
 * - nativeCreate 末两参数 playbackLowLatency / playbackPreferCurrent：
 *   false = NONE + SHARED / FollowSystem，true = LOW_LATENCY + SHARED / PreferCurrent。
 * - nativeCreateV2：毫秒口径创建入口（`aqua_client_ms_config_t` +
 *   `aqua_client_create_ex`）。基础参数与 nativeCreate 相同（不含槽/包周期调优
 *   参数），末参 msPayload 为 DoubleArray(9)：
 *   [version, present_mask, capacity_ms, startup_target_ms, fixed_target_ms,
 *    floor_target_ms, stall_peak_cap_ms, stall_decay_ms_per_sec,
 *    stall_threshold_ms]。布局/封装校验在 native 侧（与 host 测试共用），
 *   不匹配返回 0。旧 nativeCreate 保持冻结，仅在 nativeCreateV2 不存在
 *   （stale `.so` → UnsatisfiedLinkError）时由 AquaClient 回退。
 * - 设备路由（doc/devices_and_switching.md §3）：
 *   nativeSetPlaybackDevice(handle, int deviceId)：-1 = 跟随系统；否则由 JNI
 *   编码为 "android:N"（Kotlin 不做字符串拼接）。结果经诊断的
 *   routeMode / switchOutcome 观察。设备 id 字符串经
 *   nativeGetPlaybackDeviceIds 查询（Array(2)：[requested, stream]，空串 = 无）。
 * - 设备集合推送（doc/devices_and_switching.md §6.1）：
 *   nativeNotifyDevicesChanged(handle, IntArray)：当前可选输出设备 id 全集；
 *   core 内部 1s 合并去抖 + 全部路由决策（跟随 / 回退 / 自动切回），
 *   Kotlin 只转发快照，不做任何路由决策。
 */
object AquaNative {
    init {
        System.loadLibrary("aqua")
    }

    // ---- 生命周期 ----
    /** 旧（v1）创建入口：槽/包周期口径，**保持冻结**。
     *
     * playbackLowLatency 仅控制 Android/AAudio 的 performance mode，不启用
     * Exclusive；playbackPreferCurrent 现恒 false（"自动切换播放设备"开关已移除；
     * 保留参数对齐 JNI/C API）。initialDeviceId = 起步目标播放设备（首流初始化前
     * 选定）：-1 = 未指定（按 playbackPreferCurrent 起步）；否则首流直接在该设备
     * 打开，起步路由 = PreferredDevice（覆盖 playbackPreferCurrent），设备失效时
     * 首流回退系统默认（连接不因此失败，降级经诊断 routeMode 观察）。
     *
     * minTargetSlots / stallPeakCap / stallPeakDecayMsPerSec /
     * stallThresholdPackets / underrunPenaltySlots = 旧 C ABI 的 JB 调优旋钮
     * （**槽/包周期口径，不是毫秒**）。App 正常路径已改走 [nativeCreateV2]；
     * 本入口只在 stale `.so` 没有 V2 方法时兜底，且调用方全部传 0（= core 默认），
     * 避免把毫秒值误当槽数。0 = core 默认；"关闭机制"的极值只在 CLI 提供。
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

    /**
     * 毫秒口径创建（v2）：`aqua_client_create_ex` + `aqua_client_ms_config_t`。
     *
     * 与 [nativeCreate] 的关系：基础连接参数逐字段同源；槽/包周期调优参数由
     * [msPayload] 取代。返回 0 = 配置被拒（负载长度/版本/present 非法，或
     * create_ex 封装校验失败）——调用方**不得**把它当成"旧 .so"回退到
     * [nativeCreate]；只有方法本身不存在（`UnsatisfiedLinkError`）才是回退条件。
     *
     * 负载布局（9 个 double）：`[version, present_mask, capacity_ms,
     * startup_target_ms, fixed_target_ms, floor_target_ms, stall_peak_cap_ms,
     * stall_decay_ms_per_sec, stall_threshold_ms]`；version 必须等于 native 的
     * `AQUA_CAPI_ABI_VERSION`（2），present 只允许 `AQUA_MS_ALL` 的位。
     */
    external fun nativeCreateV2(
        rpcIp: String,
        rpcPort: Int,
        clientName: String,
        heartbeatHandshakeIntervalMs: Int,
        playbackFramesPerBuffer: Int,
        udpForcePort: Int,
        logLevel: Int,
        playbackLowLatency: Boolean,
        playbackPreferCurrent: Boolean,
        initialDeviceId: Int,
        msPayload: DoubleArray,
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

    /** 诊断快照 LongArray(AQUA_DIAGNOSTICS_FIELD_COUNT，当前 151)；handle 无效时返回 null。 */
    /**
     * 延迟账本（模块化诊断的独立分组）。
     *
     * 与 [nativeGetDiagnostics] 不同，**不受扁平字段数契约约束**：返回的数组自带长度
     * （`raw[0]` = 本组字段数，时间量为微秒）。加字段只改本组，不会移动其它模块的下标。
     */
    external fun nativeGetLedger(handle: Long): LongArray?

    /**
     * 运行状态分组（模块化诊断）：`raw[0]` = 本组字段数，与扁平数组里的同名字段暂时重复。
     */
    external fun nativeGetStateDiag(handle: Long): LongArray?

    /**
     * 输出流几何分组：`raw[0]` = 本组字段数；端点延迟以微秒上线。
     */
    external fun nativeGetStreamDiag(handle: Long): LongArray?

    /**
     * 网络数据面分组：`raw[0]` = 本组字段数；estimator 的毫秒量以微秒上线。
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

    // ---- 播放设备切换（doc/devices_and_switching.md §5.4）----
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
