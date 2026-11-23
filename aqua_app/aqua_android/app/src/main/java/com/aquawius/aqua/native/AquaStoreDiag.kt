package com.aquawius.aqua.native

/**
 * 存店播放分组（模块化诊断，契约同 [AquaLedger]）。
 *
 * 默认播放后端就是 store：PacketStore 持时并播放，抖动缓冲空闲。
 * 爆音归因看这四个计数：`reanchors`（跳播头）、`fillSlots`（重复上一槽 + 衰减）、
 * `missingSlots`（缺槽）、`forwardJumps`（前向跳变）。
 */
class AquaStoreDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    val enabled: Int get() = intAt(1)
    val silenceFrames: Long get() = longAt(2)
    val missingSlots: Long get() = longAt(3)
    val markerSlots: Long get() = longAt(4)
    val reanchors: Long get() = longAt(5)
    val late: Long get() = longAt(6)
    val outOfWindow: Long get() = longAt(7)
    val epoch: Long get() = longAt(8)
    val playSequence: Long get() = longAt(9)
    val startLeadMs: Double get() = valueAt(10) / 1000.0
    val startSkipMs: Double get() = valueAt(11) / 1000.0
    val leadP50Ms: Double get() = valueAt(12) / 1000.0
    val leadP99Ms: Double get() = valueAt(13) / 1000.0
    val leadOverDouble: Long get() = longAt(14)
    val forwardJumps: Long get() = longAt(15)
    val plcSlots: Long get() = longAt(16)
    val fillSlots: Long get() = longAt(17)
    val plcFailSlots: Long get() = longAt(18)
    val decodeFailSlots: Long get() = longAt(19)
    val decodeP99Us: Double get() = valueAt(20)
    val initTargetMs: Double get() = valueAt(21) / 1000.0
    val targetNowMs: Double get() = valueAt(22) / 1000.0
    val targetChanges: Long get() = longAt(23)
    // 状态机恢复计数（u64 走 DropToTarget/Resync；reanchors 在 u64 下趋零）。
    val dropEvents: Long get() = longAt(24)
    val dropFrames: Long get() = longAt(25)
    val resyncEvents: Long get() = longAt(26)
    // 速率环 PI/FF + 漂移地板观测（u64；u16 rateIntegral/driftFloorMs 恒 0）。
    val driftPpm: Double get() = valueAt(27) / 1000.0       // 毫 ppm → ppm
    val driftValid: Boolean get() = longAt(28) != 0L
    val blEwmaMs: Double get() = valueAt(29) / 1000.0       // µs → ms
    val rateIntegral: Double get() = valueAt(30) / 1000000.0 // ×1e6 → 相对量
    val driftFloorMs: Double get() = valueAt(31) / 1000.0   // µs → ms
    // 锁死归因观测（slot/u32/i64/u64 原样，不走 µs 规则）。
    val playoutState: Int get() = intAt(32)          // PlayoutState 0–6
    val playFloorSlot: Long get() = longAt(33)       // 落地 play floor 槽（未落地=0）
    val arrivalAheadSlots: Long get() = longAt(34)   // A−H_slot 槽（槽单位、向下取整；仅 u64 有效，u16=0 哨兵；稳态 −1，>0=到达领先内容前沿）
    val consecutiveOow: Int get() = intAt(35)
    val maxTargetSlots: Int get() = intAt(36)        // T_max = capacity − ceil(20ms/ptime)（默认 55 槽/2ms = 45；u16 恒 capacity−2 = 53）
    val targetHeadroomSlots: Int get() = intAt(37)   // headroom（u64 10 / u16 2）
    val forwardReanchors: Long get() = longAt(38)    // 前向重锚计数
    val lastDropReason: Int get() = intAt(39)        // DropReason 0–5

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    private fun longAt(index: Int): Long =
        if (index < raw.size) raw[index] else 0L

    private fun valueAt(index: Int): Double =
        if (index < raw.size) raw[index].toDouble() else 0.0

    companion object {
        /** 与 C 头 AQUA_STORE_DIAG_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 40

        fun fromArray(raw: LongArray?): AquaStoreDiag =
            if (raw == null) AquaStoreDiag(LongArray(0)) else AquaStoreDiag(raw)
    }
}
