package com.phonecampro

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.CaptureRequest
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.util.Range
import android.util.Size
import android.view.Surface
import java.util.concurrent.atomic.AtomicBoolean

class CameraStreamer(
    private val context: Context,
    private val onEncodedFrame: (codec: Byte, flags: Short, timestampUs: Long, data: ByteArray) -> Unit,
    private val onActiveConfigChanged: (Protocol.StreamConfig, caps: Int) -> Unit,
    private val onStatusLog: (String) -> Unit
) {
    private val cameraManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
    private var bgThread: HandlerThread? = null
    private var bgHandler: Handler? = null

    private var cameraDevice: CameraDevice? = null
    private var captureSession: CameraCaptureSession? = null
    private var mediaCodec: MediaCodec? = null
    private var encoderSurface: Surface? = null
    private var previewSurface: Surface? = null

    private var activeConfig = Protocol.StreamConfig()
    private var currentControl = Protocol.CameraControl()
    private var codecConfigBytes: ByteArray? = null
    private val encoderRunning = AtomicBoolean(false)
    private var drainThread: Thread? = null

    private var isHighSpeedMode = false
    private var currentCameraId: String = "0"
    @Volatile private var currentSensorOrientation: Int = 90
    @Volatile private var currentIsFront: Boolean = false

    fun getSensorOrientationAndFacing(): Pair<Int, Boolean> =
        currentSensorOrientation to currentIsFront

    fun getActiveWidthHeight(): Pair<Int, Int> =
        activeConfig.width to activeConfig.height

    fun startThread() {
        if (bgThread == null) {
            bgThread = HandlerThread("PhoneCam2Bg").also { it.start() }
            bgHandler = Handler(bgThread!!.looper)
        }
    }

    fun stopThread() {
        stop()
        bgThread?.quitSafely()
        try { bgThread?.join(1000) } catch (_: Exception) {}
        bgThread = null
        bgHandler = null
    }

    fun queryCapabilities(): Int {
        var caps = 4 // HEVC usually supported on API 26+
        try {
            val id = selectCameraId(Protocol.LENS_BACK_MAIN)
            val chars = cameraManager.getCameraCharacteristics(id)
            val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return caps

            // Check 1080p @ 120fps high-speed capability
            val hsSizes = map.highSpeedVideoSizes
            if (hsSizes != null && hsSizes.any { it.width == 1920 && it.height == 1080 }) {
                val ranges = map.getHighSpeedVideoFpsRangesFor(Size(1920, 1080))
                if (ranges.any { it.upper >= 120 }) caps = caps or 1
            }

            // Check 4K @ 30fps capability
            val sizes = map.getOutputSizes(MediaCodec::class.java)
            if (sizes != null && sizes.any { it.width >= 3840 && it.height >= 2160 }) {
                caps = caps or 2
            }
        } catch (_: Exception) {
        }
        return caps
    }

    @SuppressLint("MissingPermission")
    fun start(config: Protocol.StreamConfig, previewTexture: SurfaceTexture?) {
        startThread()
        bgHandler?.post {
            stopInternal()
            activeConfig = config
            val cameraId = selectCameraId(config.lens)
            currentCameraId = cameraId

            try {
                val chars = cameraManager.getCameraCharacteristics(cameraId)
                currentSensorOrientation = chars.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90
                currentIsFront = (chars.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_FRONT)
                val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
                    ?: throw IllegalStateException("StreamConfigurationMap alınamadı")

                val negotiated = negotiateMode(config, map)
                activeConfig = negotiated.first
                isHighSpeedMode = negotiated.second

                previewTexture?.setDefaultBufferSize(
                    minOf(activeConfig.width, 1920),
                    minOf(activeConfig.height, 1080)
                )
                previewSurface = previewTexture?.let { Surface(it) }

                setupEncoder(activeConfig)

                onActiveConfigChanged(activeConfig, queryCapabilities())
                onStatusLog("Kamera açılıyor: ${activeConfig.width}x${activeConfig.height} @ ${activeConfig.fps} FPS (${if (isHighSpeedMode) "HighSpeed" else "Standart"})")

                cameraManager.openCamera(cameraId, object : CameraDevice.StateCallback() {
                    override fun onOpened(camera: CameraDevice) {
                        cameraDevice = camera
                        createSession(camera, chars)
                    }

                    override fun onDisconnected(camera: CameraDevice) {
                        camera.close()
                        cameraDevice = null
                    }

                    override fun onError(camera: CameraDevice, error: Int) {
                        camera.close()
                        cameraDevice = null
                        onStatusLog("Kamera hatası: $error")
                    }
                }, bgHandler)
            } catch (e: Exception) {
                onStatusLog("Başlatma hatası: ${e.message}")
            }
        }
    }

    fun stop() {
        bgHandler?.post { stopInternal() }
    }

    fun requestKeyFrame() {
        try {
            val params = Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
            }
            mediaCodec?.setParameters(params)
        } catch (_: Exception) {
        }
    }

    fun applyCameraControl(ctrl: Protocol.CameraControl) {
        currentControl = ctrl
        bgHandler?.post {
            val session = captureSession ?: return@post
            val device = cameraDevice ?: return@post
            try {
                val chars = cameraManager.getCameraCharacteristics(currentCameraId)
                val reqBuilder = buildCaptureRequest(device, chars) ?: return@post
                if (isHighSpeedMode && session is CameraConstrainedHighSpeedCaptureSession) {
                    val burst = session.createHighSpeedRequestList(reqBuilder.build())
                    session.setRepeatingBurst(burst, null, bgHandler)
                } else {
                    session.setRepeatingRequest(reqBuilder.build(), null, bgHandler)
                }
            } catch (_: Exception) {
            }
        }
    }

    private fun stopInternal() {
        encoderRunning.set(false)
        try { captureSession?.stopRepeating() } catch (_: Exception) {}
        try { captureSession?.close() } catch (_: Exception) {}
        captureSession = null

        try { cameraDevice?.close() } catch (_: Exception) {}
        cameraDevice = null

        try { mediaCodec?.signalEndOfInputStream() } catch (_: Exception) {}
        drainThread?.interrupt()
        try { drainThread?.join(500) } catch (_: Exception) {}
        drainThread = null

        try { mediaCodec?.stop() } catch (_: Exception) {}
        try { mediaCodec?.release() } catch (_: Exception) {}
        mediaCodec = null

        try { encoderSurface?.release() } catch (_: Exception) {}
        encoderSurface = null

        try { previewSurface?.release() } catch (_: Exception) {}
        previewSurface = null
        codecConfigBytes = null
    }

    private fun selectCameraId(lens: Byte): String {
        val ids = cameraManager.cameraIdList
        if (ids.isEmpty()) return "0"

        val wantFront = (lens == Protocol.LENS_FRONT)
        val backCams = mutableListOf<Pair<String, Float>>()
        var frontCam: String? = null

        for (id in ids) {
            val chars = cameraManager.getCameraCharacteristics(id)
            val facing = chars.get(CameraCharacteristics.LENS_FACING) ?: continue
            val focals = chars.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)
            val focal = focals?.firstOrNull() ?: 4.0f
            if (facing == CameraCharacteristics.LENS_FACING_FRONT && frontCam == null) {
                frontCam = id
            } else if (facing == CameraCharacteristics.LENS_FACING_BACK) {
                backCams.add(id to focal)
            }
        }

        if (wantFront && frontCam != null) return frontCam
        if (backCams.isEmpty()) return ids.first()

        // Sort back cameras by focal length (ultrawide < main < telephoto)
        backCams.sortBy { it.second }
        return when (lens) {
            Protocol.LENS_BACK_WIDE -> backCams.first().first
            Protocol.LENS_BACK_TELE -> backCams.last().first
            else -> {
                // Main camera is typically the first logical back camera ("0") or middle focal length
                backCams.find { it.first == "0" }?.first ?: backCams[backCams.size / 2].first
            }
        }
    }

    private fun negotiateMode(
        req: Protocol.StreamConfig,
        map: android.hardware.camera2.params.StreamConfigurationMap
    ): Pair<Protocol.StreamConfig, Boolean> {
        // 1. High-speed capture path (e.g. 1080p @ 120fps)
        if (req.fps > 60) {
            val hsSizes = map.highSpeedVideoSizes
            val targetSize = Size(req.width, req.height)
            if (hsSizes != null && hsSizes.contains(targetSize)) {
                val ranges = map.getHighSpeedVideoFpsRangesFor(targetSize)
                val exact120 = ranges.firstOrNull { it.lower == req.fps && it.upper == req.fps }
                    ?: ranges.firstOrNull { it.upper >= req.fps }
                if (exact120 != null) {
                    return req.copy(fps = exact120.upper) to true
                }
            }
            // Fallback to 60fps standard if device lacks 120fps Camera2 high-speed
            onStatusLog("Cihaz bu lenste 120 FPS High-Speed desteklemiyor, 60 FPS moduna geçildi.")
            return req.copy(fps = 60) to false
        }

        // 2. Standard capture path (4K @ 30fps, 1080p @ 60fps, 1080p @ 30fps, 720p @ 60fps)
        val outSizes = map.getOutputSizes(MediaCodec::class.java)
        val chosenSize = outSizes?.firstOrNull { it.width == req.width && it.height == req.height }
            ?: outSizes?.minByOrNull { kotlin.math.abs(it.width - req.width) + kotlin.math.abs(it.height - req.height) }
            ?: Size(1920, 1080)

        return req.copy(width = chosenSize.width, height = chosenSize.height) to false
    }

    private fun setupEncoder(cfg: Protocol.StreamConfig) {
        val mime = if (cfg.codec == Protocol.CODEC_HEVC) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
        val format = MediaFormat.createVideoFormat(mime, cfg.width, cfg.height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, cfg.bitrateKbps * 1000)
            setInteger(MediaFormat.KEY_FRAME_RATE, cfg.fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0) // Zero B-frame latency
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
            setInteger(MediaFormat.KEY_PRIORITY, 0) // Real-time priority
        }

        val codec = MediaCodec.createEncoderByType(mime)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        encoderSurface = codec.createInputSurface()
        codec.start()
        mediaCodec = codec

        encoderRunning.set(true)
        drainThread = Thread({ drainEncoderLoop(codec, cfg.codec) }, "MediaCodecDrain").apply {
            priority = Thread.MAX_PRIORITY
            start()
        }
    }

    private fun drainEncoderLoop(codec: MediaCodec, codecId: Byte) {
        val info = MediaCodec.BufferInfo()
        while (encoderRunning.get()) {
            val outIdx = try {
                codec.dequeueOutputBuffer(info, 25_000)
            } catch (_: Exception) {
                break
            }
            if (outIdx >= 0) {
                try {
                    val buf = codec.getOutputBuffer(outIdx)
                    if (buf != null && info.size > 0) {
                        buf.position(info.offset)
                        buf.limit(info.offset + info.size)
                        val chunk = ByteArray(info.size)
                        buf.get(chunk)

                        val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                        val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0

                        if (isConfig) {
                            codecConfigBytes = chunk
                        } else {
                            val payload: ByteArray
                            var flags: Short = 0
                            if (isKey) {
                                flags = (flags.toInt() or Protocol.FRAME_FLAG_KEYFRAME.toInt()).toShort()
                                val spsPps = codecConfigBytes
                                if (spsPps != null) {
                                    flags = (flags.toInt() or Protocol.FRAME_FLAG_CONFIG.toInt()).toShort()
                                    payload = ByteArray(spsPps.size + chunk.size)
                                    System.arraycopy(spsPps, 0, payload, 0, spsPps.size)
                                    System.arraycopy(chunk, 0, payload, spsPps.size, chunk.size)
                                } else {
                                    payload = chunk
                                }
                            } else {
                                payload = chunk
                            }
                            onEncodedFrame(codecId, flags, info.presentationTimeUs, payload)
                        }
                    }
                } finally {
                    try { codec.releaseOutputBuffer(outIdx, false) } catch (_: Exception) {}
                }
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun createSession(camera: CameraDevice, chars: CameraCharacteristics) {
        val encSurf = encoderSurface ?: return
        val targets = mutableListOf(encSurf)
        // In constrained high-speed mode (120fps), preview surface must match high-speed size constraints;
        // keeping only encoderSurface (or same-size previewSurface) ensures maximum sensor stability.
        if (!isHighSpeedMode && previewSurface != null) {
            targets.add(previewSurface!!)
        } else if (isHighSpeedMode && previewSurface != null) {
            targets.add(previewSurface!!)
        }

        val stateCb = object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
                captureSession = session
                try {
                    val reqBuilder = buildCaptureRequest(camera, chars) ?: return
                    if (isHighSpeedMode && session is CameraConstrainedHighSpeedCaptureSession) {
                        val burst = session.createHighSpeedRequestList(reqBuilder.build())
                        session.setRepeatingBurst(burst, null, bgHandler)
                    } else {
                        session.setRepeatingRequest(reqBuilder.build(), null, bgHandler)
                    }
                    onStatusLog("Yayın hazır: ${activeConfig.width}x${activeConfig.height} @ ${activeConfig.fps} FPS")
                } catch (e: Exception) {
                    onStatusLog("Oturum başlatma hatası: ${e.message}")
                }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
                onStatusLog("Kamera oturumu yapılandırılamadı (${activeConfig.width}x${activeConfig.height}@${activeConfig.fps})")
            }
        }

        try {
            if (isHighSpeedMode) {
                camera.createConstrainedHighSpeedCaptureSession(targets, stateCb, bgHandler)
            } else {
                camera.createCaptureSession(targets, stateCb, bgHandler)
            }
        } catch (e: Exception) {
            onStatusLog("createSession hatası: ${e.message}")
        }
    }

    private fun buildCaptureRequest(camera: CameraDevice, chars: CameraCharacteristics): CaptureRequest.Builder? {
        val encSurf = encoderSurface ?: return null
        val builder = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD)
        builder.addTarget(encSurf)
        previewSurface?.let { builder.addTarget(it) }

        builder.set(CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO)
        builder.set(
            CaptureRequest.CONTROL_AF_MODE,
            if (currentControl.autoFocus) CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO
            else CaptureRequest.CONTROL_AF_MODE_OFF
        )
        builder.set(
            CaptureRequest.FLASH_MODE,
            if (currentControl.torchOn) CaptureRequest.FLASH_MODE_TORCH
            else CaptureRequest.FLASH_MODE_OFF
        )
        builder.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, currentControl.exposureComp)

        if (isHighSpeedMode) {
            val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
            val ranges = map?.getHighSpeedVideoFpsRangesFor(Size(activeConfig.width, activeConfig.height))
            val best = ranges?.firstOrNull { it.lower == activeConfig.fps && it.upper == activeConfig.fps }
                ?: ranges?.firstOrNull { it.upper >= activeConfig.fps }
            if (best != null) {
                builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, best)
            }
        } else {
            val ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
            val best = ranges?.firstOrNull { it.lower == activeConfig.fps && it.upper == activeConfig.fps }
                ?: ranges?.firstOrNull { it.upper == activeConfig.fps }
                ?: Range(activeConfig.fps, activeConfig.fps)
            builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, best)
        }

        // Video stabilization off in 120fps mode to avoid latency/crop; optional otherwise
        builder.set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE, CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_OFF)
        return builder
    }
}
