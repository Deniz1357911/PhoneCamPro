package com.phonecampro

import java.nio.ByteBuffer
import java.nio.ByteOrder

object Protocol {
    const val DEFAULT_STREAM_PORT = 55555
    const val DEFAULT_DISCOVERY_PORT = 55556

    const val PACKET_MAGIC = 0x5043414D // "PCAM"
    const val PROTOCOL_VERSION = 1

    const val CODEC_H264: Byte = 1
    const val CODEC_HEVC: Byte = 2

    const val LENS_BACK_MAIN: Byte = 0
    const val LENS_FRONT: Byte = 1
    const val LENS_BACK_WIDE: Byte = 2
    const val LENS_BACK_TELE: Byte = 3

    const val PKT_HELLO: Byte = 1
    const val PKT_VIDEO_FRAME: Byte = 2
    const val PKT_SET_CONFIG: Byte = 3
    const val PKT_REQUEST_IDR: Byte = 4
    const val PKT_CAMERA_CTRL: Byte = 5
    const val PKT_PING: Byte = 6
    const val PKT_PONG: Byte = 7
    const val PKT_ORIENTATION: Byte = 8

    const val FRAME_FLAG_KEYFRAME: Short = 1
    const val FRAME_FLAG_CONFIG: Short = 2

    const val HEADER_SIZE = 20

    data class StreamConfig(
        val width: Int = 1920,
        val height: Int = 1080,
        val fps: Int = 120,
        val codec: Byte = CODEC_H264,
        val lens: Byte = LENS_BACK_MAIN,
        val bitrateKbps: Int = 35000,
        val rotationDeg: Int = 0
    )

    data class CameraControl(
        val zoomRatio: Float = 1.0f,
        val exposureComp: Int = 0,
        val torchOn: Boolean = false,
        val autoFocus: Boolean = true,
        val focusDistance: Float = 0.0f
    )

    fun buildHeader(
        type: Byte,
        codec: Byte,
        flags: Short,
        payloadSize: Int,
        timestampUs: Long
    ): ByteArray {
        val bb = ByteBuffer.allocate(HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN)
        bb.putInt(PACKET_MAGIC)
        bb.put(type)
        bb.put(codec)
        bb.putShort(flags)
        bb.putInt(payloadSize)
        bb.putLong(timestampUs)
        return bb.array()
    }

    fun buildHelloPayload(
        config: StreamConfig,
        capabilities: Int,
        deviceName: String
    ): ByteArray {
        // 4 (protocolVersion) + 16 (StreamConfigPayload) + 4 (capabilities) + 64 (deviceName) = 88 bytes
        val bb = ByteBuffer.allocate(88).order(ByteOrder.LITTLE_ENDIAN)
        bb.putInt(PROTOCOL_VERSION)
        bb.putShort(config.width.toShort())
        bb.putShort(config.height.toShort())
        bb.putShort(config.fps.toShort())
        bb.put(config.codec)
        bb.put(config.lens)
        bb.putInt(config.bitrateKbps)
        bb.putShort(config.rotationDeg.toShort())
        bb.putShort(0) // reserved
        bb.putInt(capabilities)

        val nameBytes = deviceName.toByteArray(Charsets.UTF_8)
        val padded = ByteArray(64)
        System.arraycopy(nameBytes, 0, padded, 0, minOf(nameBytes.size, 63))
        bb.put(padded)
        return bb.array()
    }

    fun parseStreamConfig(payload: ByteArray): StreamConfig {
        val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val w = bb.short.toInt() and 0xFFFF
        val h = bb.short.toInt() and 0xFFFF
        val fps = bb.short.toInt() and 0xFFFF
        val codec = bb.get()
        val lens = bb.get()
        val bitrateKbps = bb.int
        val rot = bb.short.toInt() and 0xFFFF
        return StreamConfig(
            width = if (w > 0) w else 1920,
            height = if (h > 0) h else 1080,
            fps = if (fps > 0) fps else 60,
            codec = codec,
            lens = lens,
            bitrateKbps = if (bitrateKbps > 0) bitrateKbps else 25000,
            rotationDeg = rot
        )
    }

    fun parseCameraControl(payload: ByteArray): CameraControl {
        val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val zoom = bb.float
        val exp = bb.short.toInt()
        val torch = bb.get().toInt() != 0
        val af = bb.get().toInt() != 0
        val focusDist = bb.float
        return CameraControl(zoom, exp, torch, af, focusDist)
    }
}
