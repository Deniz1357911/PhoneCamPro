package com.phonecampro

import android.os.Build
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface
import java.util.concurrent.atomic.AtomicBoolean

class LanDiscovery(private val capabilitiesProvider: () -> Int) {

    private val running = AtomicBoolean(false)
    private var thread: Thread? = null

    fun start() {
        if (!running.compareAndSet(false, true)) return
        thread = Thread({
            val deviceName = "${Build.MANUFACTURER} ${Build.MODEL}".replace("|", " ").trim()
            var sock: DatagramSocket? = null
            try {
                sock = DatagramSocket().apply { broadcast = true }
                while (running.get()) {
                    try {
                        val caps = capabilitiesProvider()
                        val msg = "PHONECAM|$deviceName|${Protocol.DEFAULT_STREAM_PORT}|$caps"
                        val data = msg.toByteArray(Charsets.UTF_8)

                        // Broadcast on all active IPv4 interfaces + global 255.255.255.255
                        val targets = mutableSetOf(InetAddress.getByName("255.255.255.255"))
                        val ifaces = NetworkInterface.getNetworkInterfaces()
                        while (ifaces != null && ifaces.hasMoreElements()) {
                            val ni = ifaces.nextElement()
                            if (!ni.isUp || ni.isLoopback) continue
                            for (ia in ni.interfaceAddresses) {
                                val bcast = ia.broadcast
                                if (bcast is Inet4Address) {
                                    targets.add(bcast)
                                }
                            }
                        }

                        for (addr in targets) {
                            val pkt = DatagramPacket(data, data.size, addr, Protocol.DEFAULT_DISCOVERY_PORT)
                            sock.send(pkt)
                        }
                    } catch (_: Exception) {
                    }
                    Thread.sleep(1000)
                }
            } catch (_: Exception) {
            } finally {
                sock?.close()
            }
        }, "LanDiscovery").apply { isDaemon = true; start() }
    }

    fun stop() {
        running.set(false)
        thread?.interrupt()
        thread = null
    }

    companion object {
        fun getLocalIpv4Addresses(): List<String> {
            val out = mutableListOf<String>()
            try {
                val ifaces = NetworkInterface.getNetworkInterfaces()
                while (ifaces != null && ifaces.hasMoreElements()) {
                    val ni = ifaces.nextElement()
                    if (!ni.isUp || ni.isLoopback) continue
                    val addrs = ni.inetAddresses
                    while (addrs.hasMoreElements()) {
                        val a = addrs.nextElement()
                        if (a is Inet4Address && !a.isLoopbackAddress) {
                            a.hostAddress?.let { out.add(it) }
                        }
                    }
                }
            } catch (_: Exception) {
            }
            return out
        }
    }
}
