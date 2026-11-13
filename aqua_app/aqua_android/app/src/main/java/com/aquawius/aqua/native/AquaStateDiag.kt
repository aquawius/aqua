package com.aquawius.aqua.native

/**
 * 运行状态分组（模块化诊断，契约同 [AquaLedger]）。
 *
 * `raw[0]` 是本组字段数；加字段只改本组，不会移动其它模块在扁平数组里的下标。
 */
class AquaStateDiag private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    val runtimeState: Int get() = intAt(1)
    val playbackRunning: Boolean get() = intAt(2) != 0
    val playbackState: Int get() = intAt(3)
    val routeMode: Int get() = intAt(4)
    val switchOutcome: Int get() = intAt(5)
    val switchError: Int get() = intAt(6)
    val switchDurationMs: Int get() = intAt(7)

    /** 切换事务序号：outcome+error 可能两次相同，UI 靠它判定「又切了一次」。 */
    val switchSeq: Int get() = intAt(8)

    private fun intAt(index: Int): Int =
        if (index < raw.size) raw[index].toInt() else 0

    companion object {
        /** 与 C 头 AQUA_STATE_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 9

        fun fromArray(raw: LongArray?): AquaStateDiag =
            if (raw == null) AquaStateDiag(LongArray(0)) else AquaStateDiag(raw)
    }
}
