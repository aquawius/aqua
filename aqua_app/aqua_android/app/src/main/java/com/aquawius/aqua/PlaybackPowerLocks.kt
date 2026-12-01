package com.aquawius.aqua

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import android.os.Build
import android.os.PowerManager
import android.util.Log

/**
 * 播放期间持有的电源锁：
 *
 * - [PowerManager.PARTIAL_WAKE_LOCK]：熄屏后 CPU 不被挂起，网络收包和 AAudio 回调
 *   继续运行；不亮屏。
 * - [WifiManager.WifiLock]：播放时让 Wi-Fi 走低延迟/高性能模式，避免省电策略把
 *   收包压成 100ms 级停顿。仅在当前默认网络确实是 Wi-Fi 时持有；移动网络下释放。
 *
 * 单一持有者 = [AquaService] 的主线程更新循环。只允许主线程调用，避免和
 * Service 生命周期交叉加锁。所有 acquire/release 都是幂等的；重连不会叠加。
 */
internal class PlaybackPowerLocks(context: Context) {

    companion object {
        private const val TAG = "AquaPowerLocks"
        private const val WAKE_TAG = "aqua:playback"
        private const val WIFI_TAG = "aqua:wifi"

        // 有期限的租约：Service 泄漏/卡死时 OS 最多 10 分钟后自动回收；
        // 正常播放时 500ms 更新循环会在到期后立即续租。
        private const val WAKE_LOCK_TIMEOUT_MS = 10L * 60L * 1000L
    }

    private val appContext = context.applicationContext
    private val powerManager = appContext.getSystemService(PowerManager::class.java)
    private val wifiManager = appContext.getSystemService(WifiManager::class.java)
    private val connectivityManager =
        appContext.getSystemService(ConnectivityManager::class.java)

    private var wakeLock: PowerManager.WakeLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var lastWakeHeld = false
    private var lastWifiHeld = false

    /**
     * 按当前播放/网络状态同步锁。每个 Service 轮询 tick 调用一次。
     * `running=false` 时立刻释放两把锁；`running=true` 时：
     * - WakeLock 必须持有；
     * - 默认网络是 Wi-Fi 才持有 WifiLock，切换到蜂窝/Wi-Fi 关闭时释放。
     */
    fun update(running: Boolean) {
        if (!running) {
            releaseAll()
            return
        }
        acquireWakeLock()
        if (isWifiActive()) {
            acquireWifiLock()
        } else {
            releaseWifiLock()
        }
    }

    /** 幂等释放。Service.onDestroy / 播放停止时调用。 */
    fun releaseAll() {
        releaseWifiLock()
        releaseWakeLock()
    }

    private fun acquireWakeLock() {
        if (wakeLock?.isHeld == true) return
        try {
            val lock = wakeLock ?: powerManager.newWakeLock(
                PowerManager.PARTIAL_WAKE_LOCK,
                WAKE_TAG,
            ).apply {
                setReferenceCounted(false)
            }.also { wakeLock = it }
            lock.acquire(WAKE_LOCK_TIMEOUT_MS)
            if (!lastWakeHeld) {
                lastWakeHeld = true
                Log.i(TAG, "wake lock acquired (10min lease)")
            }
        } catch (e: SecurityException) {
            // WAKE_LOCK 是普通权限；缺失/厂商策略拒绝时只降级，不能让播放崩溃。
            Log.w(TAG, "wake lock acquisition failed", e)
        } catch (e: RuntimeException) {
            Log.w(TAG, "wake lock acquisition failed", e)
        }
    }

    private fun acquireWifiLock() {
        if (wifiLock?.isHeld == true) return
        try {
            val lock = wifiLock ?: createWifiLock().also { wifiLock = it }
            lock.acquire()
            if (!lastWifiHeld) {
                lastWifiHeld = true
                Log.i(TAG, "wifi lock acquired")
            }
        } catch (e: SecurityException) {
            Log.w(TAG, "wifi lock acquisition failed", e)
        } catch (e: RuntimeException) {
            Log.w(TAG, "wifi lock acquisition failed", e)
        }
    }

    @Suppress("DEPRECATION")
    private fun createWifiLock(): WifiManager.WifiLock {
        // API 29 的 low-latency 模式专为实时音频/通话设计；旧版本退回 high-perf。
        val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            WifiManager.WIFI_MODE_FULL_LOW_LATENCY
        } else {
            WifiManager.WIFI_MODE_FULL_HIGH_PERF
        }
        return wifiManager.createWifiLock(mode, WIFI_TAG).apply {
            setReferenceCounted(false)
        }
    }

    private fun releaseWakeLock() {
        val lock = wakeLock ?: return
        if (lock.isHeld) {
            lock.release()
            Log.i(TAG, "wake lock released")
        }
        lastWakeHeld = false
    }

    private fun releaseWifiLock() {
        val lock = wifiLock ?: return
        if (lock.isHeld) {
            lock.release()
            Log.i(TAG, "wifi lock released")
        }
        lastWifiHeld = false
    }

    /** 仅使用 ACCESS_NETWORK_STATE；不注册回调，跟随 Service 的 500ms 轮询。 */
    @Suppress("DEPRECATION") // allNetworks: API 31 起弃用，仅用于无 activeNetwork 的回退。
    private fun isWifiActive(): Boolean {
        return try {
            val active = connectivityManager.activeNetwork
            val activeIsWifi = active != null &&
                    connectivityManager.getNetworkCapabilities(active)
                        ?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true
            // 非空 activeNetwork 是权威：VPN/蜂窝/未知都直接判 false，即使
            // allNetworks 里仍有已连接 Wi-Fi，也不能为蜂窝流量持 WifiLock。
            // 仅在系统没有 activeNetwork 时回退扫描已连接 Wi-Fi。
            val connectedWifiAvailable = if (active == null) {
                connectivityManager.allNetworks.any { network ->
                    connectivityManager.getNetworkCapabilities(network)
                        ?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true
                }
            } else {
                false
            }
            shouldHoldWifiLock(active != null, activeIsWifi, connectedWifiAvailable)
        } catch (e: SecurityException) {
            Log.w(TAG, "network state unavailable", e)
            false
        } catch (e: RuntimeException) {
            Log.w(TAG, "network state unavailable", e)
            false
        }
    }
}

/** 纯策略：只有 active Wi-Fi，或“没有 activeNetwork 但存在已连接 Wi-Fi”才持锁。 */
internal fun shouldHoldWifiLock(
    activeNetworkPresent: Boolean,
    activeNetworkIsWifi: Boolean,
    connectedWifiAvailable: Boolean,
): Boolean = activeNetworkIsWifi || (!activeNetworkPresent && connectedWifiAvailable)
