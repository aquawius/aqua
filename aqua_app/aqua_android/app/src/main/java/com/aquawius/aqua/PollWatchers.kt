package com.aquawius.aqua

/**
 * 轮询解释基线（原 AquaController 的主线程私有字段）拆成的纯状态机：
 * 不碰 Compose 状态、线程与 native 句柄；时间一律由调用方注入，JVM 可单测。
 * [AquaController.applyPoll] 只把它们的结论写回可观察状态与日志。
 */

/** 播放设备切换结果观察：基线 seq/outcome 变化且正在播放时给出横幅措辞。 */
class SwitchOutcomeWatcher {
    private var lastSeq = -1
    private var lastOutcome: AquaSwitchOutcome? = null

    /** 本拍应显示的横幅措辞；null = 无变化或不在播放（不显示）。 */
    fun observe(seq: Int, outcome: AquaSwitchOutcome?, isRunning: Boolean): String? {
        val changed = lastSeq >= 0 && (seq != lastSeq || outcome != lastOutcome)
        lastSeq = seq
        lastOutcome = outcome
        if (!isRunning || !changed) return null
        return when (outcome) {
            AquaSwitchOutcome.SWITCHED -> "播放设备已切换"
            AquaSwitchOutcome.ROLLED_BACK -> "切换失败，已恢复原设备"
            AquaSwitchOutcome.FELL_BACK_TO_SYSTEM -> "设备已断开，已回退系统输出"
            AquaSwitchOutcome.FATAL -> "切换失败：所有候选设备都打不开，播放已停止"
            else -> null
        }
    }

    /** setPlaybackDevice 的回执路径：把当前 seq/outcome 记为新基线。 */
    fun noteBaseline(seq: Int?, outcome: AquaSwitchOutcome?) {
        seq?.let { lastSeq = it }
        lastOutcome = outcome
    }

    fun reset() {
        lastSeq = -1
        lastOutcome = null
    }
}

/** 音频错误 epoch 观察：epoch 变化时给出 Raised / Cleared，措辞即 error label。 */
class AudioErrorWatcher {
    sealed interface Event {
        data class Raised(val text: String) : Event
        data class Cleared(val text: String) : Event
    }

    private var lastEpoch = -1L
    private var active = false
    private var activeText = ""

    fun observe(epoch: Long, error: AquaAudioError): Event? {
        if (epoch == lastEpoch) return null
        lastEpoch = epoch
        return if (error != AquaAudioError.NONE) {
            active = true
            activeText = error.label
            Event.Raised(error.label)
        } else if (active) {
            active = false
            val text = activeText
            activeText = ""
            Event.Cleared(text)
        } else {
            null
        }
    }

    fun reset() {
        lastEpoch = -1L
        active = false
        activeText = ""
    }

    /** connect() 的重置口径：只清措辞基准，不动 epoch/active（与原实现一致）。 */
    fun forgetActiveText() {
        activeText = ""
    }
}

/** 瞬时横幅（切换/外部通知）的 TTL 持有者；显示与过期判定分离。 */
class SwitchNoticeState(private val ttlMs: Long) {
    var text: String? = null
        private set
    private var shownAtMs = 0L

    fun show(message: String, nowMs: Long) {
        text = message
        shownAtMs = nowMs
    }

    /** 过期则清空并返回 true。 */
    fun expire(nowMs: Long): Boolean {
        if (text != null && nowMs - shownAtMs > ttlMs) {
            text = null
            return true
        }
        return false
    }

    fun clear() {
        text = null
    }
}

/** 简要日志环：Compose 可观察列表 + 有界裁剪（UI 线程写）。 */
class UiLogRing(private val capacity: Int = 500) {
    val lines = androidx.compose.runtime.mutableStateListOf<String>()

    fun append(line: String) {
        lines.add(line)
        if (lines.size > capacity) {
            lines.removeRange(0, lines.size - capacity)
        }
    }
}
