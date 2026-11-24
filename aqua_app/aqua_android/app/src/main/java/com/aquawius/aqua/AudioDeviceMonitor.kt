package com.aquawius.aqua

import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.os.Handler
import android.os.Looper

/**
 * 播放设备监视器：设备列表 + 变化通知（doc/devices_and_switching.md §3 + §5）。
 *
 * MainActivity 进程级持有（App 启动即工作：设备列表不依赖连接；
 * 后台播放期间 Activity 仅 onStop 不销毁，回调持续有效）。
 * AudioDeviceCallback 固定派发到主线程（显式
 * Handler），回调体只做快照转发——合并去抖与全部路由决策（跟随 /
 * 回退 / 自动切回）在 core（经 nativeNotifyDevicesChanged）。
 *
 * - 设备列表：用户可感知的输出设备（主页设备弹层的数据源 + 推送给
 *   core 的事件快照）；注册时的初始快照同样转发（core 作基线记录）。
 */
class AudioDeviceMonitor(private val audioManager: AudioManager) {

    /** 输出设备列表变化（主线程回调；参数为当前快照）。 */
    var onDevicesChanged: ((List<AudioDeviceInfo>) -> Unit)? = null

    private val callback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(added: Array<out AudioDeviceInfo>) {
            refresh()
        }

        override fun onAudioDevicesRemoved(removed: Array<out AudioDeviceInfo>) {
            refresh()
        }
    }

    fun start() {
        // 注册前先推一份初始快照（core 的设备事件基线）；
        // registerAudioDeviceCallback 会立即以现有设备再回调一次，幂等无害。
        refresh()
        audioManager.registerAudioDeviceCallback(callback, Handler(Looper.getMainLooper()))
    }

    fun stop() {
        audioManager.unregisterAudioDeviceCallback(callback)
    }

    private fun refresh() {
        // 推给 core 的是未过滤 sink 全集（存在性判断用）：AAudio 回读的是原始
        // sink（可能落在白名单外，如听筒），若推过滤子集，active_gone 会在每份
        // 快照上误成立 → 10s/3 预算耗尽 → Fatal。弹层过滤由 Controller 做。
        val outputs = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
            .filter { it.isSink }
        onDevicesChanged?.invoke(outputs)
    }

    companion object {
        /** 用户可感知的输出设备类型（弹层范围；排除听筒/通话等）。 */
        fun isSelectableOutput(device: AudioDeviceInfo): Boolean {
            if (!device.isSink) return false
            return when (device.type) {
                AudioDeviceInfo.TYPE_BUILTIN_SPEAKER,
                AudioDeviceInfo.TYPE_WIRED_HEADSET,
                AudioDeviceInfo.TYPE_WIRED_HEADPHONES,
                AudioDeviceInfo.TYPE_BLUETOOTH_A2DP,
                AudioDeviceInfo.TYPE_BLE_HEADSET,
                AudioDeviceInfo.TYPE_USB_HEADSET,
                AudioDeviceInfo.TYPE_USB_DEVICE,
                AudioDeviceInfo.TYPE_USB_ACCESSORY,
                AudioDeviceInfo.TYPE_HDMI,
                AudioDeviceInfo.TYPE_DOCK,
                AudioDeviceInfo.TYPE_LINE_ANALOG,
                AudioDeviceInfo.TYPE_LINE_DIGITAL,
                AudioDeviceInfo.TYPE_AUX_LINE,
                    -> true

                else -> false
            }
        }

        /** 设备类型文案（弹层 supporting 文本）。 */
        fun typeLabel(type: Int): String = when (type) {
            AudioDeviceInfo.TYPE_BUILTIN_SPEAKER -> "扬声器"
            AudioDeviceInfo.TYPE_WIRED_HEADSET -> "有线耳机"
            AudioDeviceInfo.TYPE_WIRED_HEADPHONES -> "有线耳机"
            AudioDeviceInfo.TYPE_BLUETOOTH_A2DP -> "蓝牙"
            AudioDeviceInfo.TYPE_BLE_HEADSET -> "蓝牙 LE"
            AudioDeviceInfo.TYPE_USB_HEADSET -> "USB 耳机"
            AudioDeviceInfo.TYPE_USB_DEVICE -> "USB 音频"
            AudioDeviceInfo.TYPE_USB_ACCESSORY -> "USB 配件"
            AudioDeviceInfo.TYPE_HDMI -> "HDMI"
            AudioDeviceInfo.TYPE_DOCK -> "底座"
            AudioDeviceInfo.TYPE_LINE_ANALOG -> "线路输出"
            AudioDeviceInfo.TYPE_LINE_DIGITAL -> "数字输出"
            AudioDeviceInfo.TYPE_AUX_LINE -> "AUX"
            else -> "音频设备"
        }
    }
}
