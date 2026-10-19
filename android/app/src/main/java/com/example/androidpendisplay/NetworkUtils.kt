// File: app/src/main/java/com/example/androidpendisplay/NetworkUtils.kt
package com.example.androidpendisplay

import android.util.Log
import java.net.NetworkInterface

object NetworkUtils {
    private val TAG = "NetworkUtils"
    const val DEFAULT_PC_IP = "192.168.0.16"

    fun getLocalIpAddress(): String {
        var fallback: String? = null
        return try {
            val interfaces = NetworkInterface.getNetworkInterfaces()
            while (interfaces.hasMoreElements()) {
                val iface = interfaces.nextElement()
                if (!iface.isUp || iface.isLoopback) continue
                val preferred = iface.name.lowercase().contains("wlan") ||
                        iface.name.lowercase().contains("rndis") ||
                        iface.name.lowercase().contains("usb") ||
                        iface.name.lowercase().contains("eth")
                val addresses = iface.inetAddresses
                while (addresses.hasMoreElements()) {
                    val address = addresses.nextElement()
                    val ip = address.hostAddress ?: continue
                    if (address is java.net.Inet4Address && !address.isLoopbackAddress) {
                        if (preferred) return ip
                        if (fallback == null) fallback = ip
                    }
                }
            }
            fallback ?: "Unavailable"
        } catch (e: Exception) {
            Log.e(TAG, "Failed to get local IP", e)
            "Unavailable"
        }
    }
}
