package com.phonecampro

import android.os.Build
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.atomic.AtomicBoolean

class StreamServer(
    private val onClientConnected: (remoteIp: String) -> Unit,
    private val onClientDisconnected: () -> Unit,
    private val onConfigReceived: (Protocol.StreamConfig) -> Unit,
    private val onControlReceived: (Protocol.CameraControl) -> Unit,
    private val onRequestIdr: () -> Unit
) {
    private data class QueuedFrame(
        val header: ByteArray,
        val payload: ByteArray
    )

    private val running = AtomicBoolean(false)
    private var serverSocket: ServerSocket? = null
    @Volatile private var clientSocket: Socket? = null
    private var acceptThread: Thread? = null

    // Small bounded queue prevents buffer bloat / latency buildup on slow Wi-Fi
    private val sendQueue = LinkedBlockingQueue<QueuedFrame>(6)

    @Volatile private var activeConfig: Protocol.StreamConfig = Protocol.StreamConfig()
    @Volatile private var activeCaps: Int = 0

    fun updateActiveConfig(cfg: Protocol.StreamConfig, caps: Int) {
        activeConfig = cfg
        activeCaps = caps
        if (clientSocket != null) {
            enqueueHello()
        }
    }

    fun sendOrientation(rotationDeg: Int) {
        val norm = ((rotationDeg % 360) + 360) % 360
        activeConfig = activeConfig.copy(rotationDeg = norm)
        if (!isClientConnected()) return
        val payload = ByteBuffer.allocate(2).order(ByteOrder.LITTLE_ENDIAN).putShort(norm.toShort()).array()
        val hdr = Protocol.buildHeader(
            type = Protocol.PKT_ORIENTATION,
            codec = activeConfig.codec,
            flags = 0,
            payloadSize = payload.size,
            timestampUs = System.nanoTime() / 1000L
        )
        sendQueue.offer(QueuedFrame(hdr, payload))
    }

    fun start(port: Int = Protocol.DEFAULT_STREAM_PORT) {
        if (!running.compareAndSet(false, true)) return
        acceptThread = Thread({
            try {
                val ss = ServerSocket().apply {
                    reuseAddress = true
                    bind(InetSocketAddress("0.0.0.0", port))
                }
                serverSocket = ss

                while (running.get()) {
                    val sock = try {
                        ss.accept()
                    } catch (_: Exception) {
                        break
                    }
                    handleClient(sock)
                }
            } catch (_: Exception) {
            } finally {
                try { serverSocket?.close() } catch (_: Exception) {}
                serverSocket = null
            }
        }, "StreamServerAccept").apply { isDaemon = true; start() }
    }

    fun stop() {
        running.set(false)
        try { clientSocket?.close() } catch (_: Exception) {}
        try { serverSocket?.close() } catch (_: Exception) {}
        acceptThread?.interrupt()
        acceptThread = null
    }

    fun isClientConnected(): Boolean = clientSocket?.isConnected == true && clientSocket?.isClosed == false

    fun enqueueVideoFrame(codec: Byte, flags: Short, timestampUs: Long, payload: ByteArray) {
        if (!isClientConnected()) return
        val hdr = Protocol.buildHeader(
            type = Protocol.PKT_VIDEO_FRAME,
            codec = codec,
            flags = flags,
            payloadSize = payload.size,
            timestampUs = timestampUs
        )
        // Drop oldest non-keyframe if queue is congested to guarantee low latency
        if (!sendQueue.offer(QueuedFrame(hdr, payload))) {
            sendQueue.poll()
            sendQueue.offer(QueuedFrame(hdr, payload))
        }
    }

    private fun enqueueHello() {
        val deviceName = "${Build.MANUFACTURER} ${Build.MODEL}".trim()
        val helloPayload = Protocol.buildHelloPayload(activeConfig, activeCaps, deviceName)
        val hdr = Protocol.buildHeader(
            type = Protocol.PKT_HELLO,
            codec = activeConfig.codec,
            flags = 0,
            payloadSize = helloPayload.size,
            timestampUs = System.nanoTime() / 1000L
        )
        sendQueue.offer(QueuedFrame(hdr, helloPayload))
    }

    private fun handleClient(sock: Socket) {
        try {
            sock.tcpNoDelay = true
            sock.sendBufferSize = 2 * 1024 * 1024
            sock.soTimeout = 0
        } catch (_: Exception) {}

        clientSocket = sock
        sendQueue.clear()
        val remoteIp = sock.inetAddress?.hostAddress ?: "USB/LAN"
        onClientConnected(remoteIp)
        enqueueHello()
        onRequestIdr()

        val clientAlive = AtomicBoolean(true)

        // Writer thread: drains sendQueue to TCP stream
        val writerThread = Thread({
            try {
                val out = BufferedOutputStream(sock.getOutputStream(), 256 * 1024)
                while (running.get() && clientAlive.get()) {
                    val item = sendQueue.take()
                    out.write(item.header)
                    out.write(item.payload)
                    out.flush()
                }
            } catch (_: Exception) {
                clientAlive.set(false)
                try { sock.close() } catch (_: Exception) {}
            }
        }, "StreamServerWriter").apply { isDaemon = true; start() }

        // Reader loop: reads PC -> Phone control packets
        try {
            val inp = DataInputStream(BufferedInputStream(sock.getInputStream()))
            val hdrBytes = ByteArray(Protocol.HEADER_SIZE)
            while (running.get() && clientAlive.get()) {
                inp.readFully(hdrBytes)
                val bb = ByteBuffer.wrap(hdrBytes).order(ByteOrder.LITTLE_ENDIAN)
                val magic = bb.int
                val type = bb.get()
                bb.get() // codec
                bb.short // flags
                val payloadSize = bb.int
                bb.long  // timestampUs

                if (magic != Protocol.PACKET_MAGIC || payloadSize < 0 || payloadSize > 1024 * 1024) {
                    break
                }
                val payload = ByteArray(payloadSize)
                if (payloadSize > 0) {
                    inp.readFully(payload)
                }

                when (type) {
                    Protocol.PKT_SET_CONFIG -> if (payloadSize >= 16) {
                        onConfigReceived(Protocol.parseStreamConfig(payload))
                    }
                    Protocol.PKT_CAMERA_CTRL -> if (payloadSize >= 12) {
                        onControlReceived(Protocol.parseCameraControl(payload))
                    }
                    Protocol.PKT_REQUEST_IDR -> onRequestIdr()
                    Protocol.PKT_PING -> {
                        val pongHdr = Protocol.buildHeader(Protocol.PKT_PONG, 0, 0, 0, System.nanoTime() / 1000L)
                        sendQueue.offer(QueuedFrame(pongHdr, ByteArray(0)))
                    }
                }
            }
        } catch (_: Exception) {
        } finally {
            clientAlive.set(false)
            writerThread.interrupt()
            try { sock.close() } catch (_: Exception) {}
            if (clientSocket === sock) clientSocket = null
            sendQueue.clear()
            onClientDisconnected()
        }
    }
}
