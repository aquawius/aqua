package com.aquawius.aqua.native

/**
 * 延迟账本（模块化诊断的第一个分组）。
 *
 * 与其它诊断不同，这一组**自带长度**：`raw[0]` 是本组的字段数。这样：
 *  - 新 core + 旧 UI：UI 读到 `raw.size` 与 `raw[0]` 不一致时按已读部分截断，不崩；
 *  - 加字段只改本文件（与本组的 C 头 / JNI 写入），**不会移动**扁平数组里其它模块的下标。
 *
 * 语义见 `doc/diagnostics.md §5.5`：各段之和 + 未归因 = 总延迟。
 *   total_ms       独立测量的总延迟（到达→出声）
 *   sum_ms         各段之和（只含参与求和的段）
 *   unaccounted_ms total − sum；持续偏大 = 有环节没埋点
 *   decode_ms      参考值（包在 store 段内部，不参与求和）
 *   store_ms       存店等待
 *   endpoint_ms    端点缓冲
 */
class AquaLedger private constructor(private val raw: LongArray) {

    private val valid: Boolean = raw.isNotEmpty() && raw[0].toInt() == EXPECTED_FIELD_COUNT

    val isUsable: Boolean get() = valid

    /** 独立测量的总延迟（ms）。 */
    val totalMs: Double get() = valueAt(1)

    /** 各段之和（ms）。 */
    val sumMs: Double get() = valueAt(2)

    /** 未归因 = total − sum；应接近 0。 */
    val unaccountedMs: Double get() = valueAt(3)

    /** 解码耗时（ms，参考值）。 */
    val decodeMs: Double get() = valueAt(4)

    /** 存店等待（ms）。 */
    val storeMs: Double get() = valueAt(5)

    /** 端点缓冲（ms）。 */
    val endpointMs: Double get() = valueAt(6)

    /** 账本是否自洽：各段 + 未归因 ≈ 总延迟。阈值 0.5 ms 容差。 */
    val consistent: Boolean
        get() = isUsable && kotlin.math.abs(sumMs + unaccountedMs - totalMs) <= 0.5

    // 截断读取：字段数比本端少时返回 0 而不是抛越界（新 core + 旧 UI 的兼容路径）。
    private fun valueAt(index: Int): Double =
        if (index < raw.size) raw[index].toLong().toDouble() / LONG_SCALE else 0.0

    companion object {
        /** 与 C 头 AQUA_LEDGER_FIELD_COUNT 一致。 */
        const val EXPECTED_FIELD_COUNT = 7

        // 线上把 ms 以 jlong 传输：整数毫秒会丢精度（0.87 ms 变 0），
        // 所以 C 侧按**微秒**放大再截断。改这里必须同步 nativeGetLedger。
        private const val LONG_SCALE = 1000.0

        fun fromArray(raw: LongArray?): AquaLedger =
            if (raw == null) AquaLedger(LongArray(0)) else AquaLedger(raw)
    }
}
