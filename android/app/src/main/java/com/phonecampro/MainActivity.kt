package com.phonecampro

import android.Manifest
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Matrix
import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.hardware.SensorManager
import android.os.Build
import android.os.Bundle
import android.view.OrientationEventListener
import android.view.Surface
import android.view.TextureView
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat

class MainActivity : AppCompatActivity() {

    private companion object {
        const val ORIENT_AUTO = 0
        const val ORIENT_PORTRAIT_LOCK = 1
        const val ORIENT_LANDSCAPE_LOCK = 2
    }

    private lateinit var previewView: TextureView
    private lateinit var tvStatus: TextView
    private lateinit var tvIpInfo: TextView
    private lateinit var btnOrientLock: Button
    private lateinit var dimOverlay: View

    private lateinit var streamer: CameraStreamer
    private lateinit var server: StreamServer
    private lateinit var discovery: LanDiscovery
    private var orientationListener: OrientationEventListener? = null

    private var currentConfig = Protocol.StreamConfig(
        width = 1920,
        height = 1080,
        fps = 120,
        codec = Protocol.CODEC_H264,
        lens = Protocol.LENS_BACK_MAIN,
        bitrateKbps = 35000,
        rotationDeg = 90
    )
    private var torchEnabled = false
    private var surfaceReady = false

    // Orientation lock state: 0=Auto, 1=Portrait Locked, 2=Landscape Locked
    private var orientLockMode = ORIENT_AUTO
    // Physical device rotation in degrees (0=portrait upright, 90=landscape left, 180=portrait inv, 270=landscape right)
    private var physicalDeviceDeg = 0
    private var lastSentStreamRot = -1

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)

        previewView = findViewById(R.id.previewView)
        tvStatus = findViewById(R.id.tvStatus)
        tvIpInfo = findViewById(R.id.tvIpInfo)
        btnOrientLock = findViewById(R.id.btnOrientLock)
        dimOverlay = findViewById(R.id.dimOverlay)

        physicalDeviceDeg = getDisplayRotationDegrees()

        server = StreamServer(
            onClientConnected = { remoteIp ->
                runOnUiThread {
                    tvStatus.text = "PC Bağlandı ($remoteIp) — ${currentConfig.width}x${currentConfig.height} @ ${currentConfig.fps} FPS"
                    pushCurrentStreamOrientation(force = true)
                }
            },
            onClientDisconnected = {
                runOnUiThread {
                    tvStatus.text = "PC bağlantısı bekleniyor (USB veya Wi-Fi)..."
                }
            },
            onConfigReceived = { cfg ->
                runOnUiThread {
                    currentConfig = cfg.copy(rotationDeg = computeStreamRotationDeg())
                    restartCamera()
                }
            },
            onControlReceived = { ctrl ->
                torchEnabled = ctrl.torchOn
                streamer.applyCameraControl(ctrl)
            },
            onRequestIdr = {
                streamer.requestKeyFrame()
            }
        )

        streamer = CameraStreamer(
            context = this,
            onEncodedFrame = { codec, flags, tsUs, data ->
                server.enqueueVideoFrame(codec, flags, tsUs, data)
            },
            onActiveConfigChanged = { negotiated, caps ->
                val rot = computeStreamRotationDeg()
                currentConfig = negotiated.copy(rotationDeg = rot)
                server.updateActiveConfig(currentConfig, caps)
                runOnUiThread {
                    configurePreviewTransform(previewView.width, previewView.height)
                    pushCurrentStreamOrientation(force = true)
                }
            },
            onStatusLog = { msg ->
                runOnUiThread { tvStatus.text = msg }
            }
        )

        discovery = LanDiscovery { streamer.queryCapabilities() }

        setupButtons()
        setupOrientationListener()
        updateIpDisplay()
        applyOrientationLockMode()

        previewView.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int) {
                surfaceReady = true
                configurePreviewTransform(width, height)
                ensurePermissionAndStart()
            }

            override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) {
                configurePreviewTransform(width, height)
                pushCurrentStreamOrientation(force = false)
            }

            override fun onSurfaceTextureDestroyed(surface: SurfaceTexture): Boolean {
                surfaceReady = false
                streamer.stop()
                return true
            }

            override fun onSurfaceTextureUpdated(surface: SurfaceTexture) {}
        }

        server.start()
        discovery.start()
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        if (orientLockMode == ORIENT_AUTO) {
            physicalDeviceDeg = getDisplayRotationDegrees()
        }
        previewView.post {
            configurePreviewTransform(previewView.width, previewView.height)
            pushCurrentStreamOrientation(force = false)
        }
    }

    private fun setupOrientationListener() {
        orientationListener = object : OrientationEventListener(this, SensorManager.SENSOR_DELAY_NORMAL) {
            override fun onOrientationChanged(orientation: Int) {
                if (orientation == ORIENTATION_UNKNOWN) return
                if (orientLockMode != ORIENT_AUTO) return

                // Map accelerometer angle (clockwise from portrait upright) -> display rotation convention:
                // 0 = upright portrait, 90 = landscape (top-left), 180 = upside-down portrait, 270 = landscape (top-right)
                val snapped = when {
                    orientation >= 325 || orientation < 35 -> 0
                    orientation in 55..125 -> 270
                    orientation in 145..215 -> 180
                    orientation in 235..305 -> 90
                    else -> return // hysteresis deadzone prevents jitter
                }
                if (snapped != physicalDeviceDeg) {
                    physicalDeviceDeg = snapped
                    pushCurrentStreamOrientation(force = false)
                }
            }
        }
        if (orientationListener?.canDetectOrientation() == true) {
            orientationListener?.enable()
        }
    }

    @Suppress("DEPRECATION")
    private fun getDisplayRotationDegrees(): Int {
        val rot = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display?.rotation ?: Surface.ROTATION_0
        } else {
            windowManager.defaultDisplay.rotation
        }
        return when (rot) {
            Surface.ROTATION_90 -> 90
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 270
            else -> 0
        }
    }

    private fun computeEffectiveDeviceDeg(): Int {
        return when (orientLockMode) {
            ORIENT_PORTRAIT_LOCK -> 0
            ORIENT_LANDSCAPE_LOCK -> 90
            else -> physicalDeviceDeg
        }
    }

    private fun computeStreamRotationDeg(): Int {
        val (sensorOrient, isFront) = streamer.getSensorOrientationAndFacing()
        val devDeg = computeEffectiveDeviceDeg()
        return if (isFront) {
            (sensorOrient + devDeg) % 360
        } else {
            (sensorOrient - devDeg + 360) % 360
        }
    }

    private fun pushCurrentStreamOrientation(force: Boolean) {
        val rot = computeStreamRotationDeg()
        if (force || rot != lastSentStreamRot) {
            lastSentStreamRot = rot
            currentConfig = currentConfig.copy(rotationDeg = rot)
            server.sendOrientation(rot)
        }
    }

    private fun applyOrientationLockMode() {
        when (orientLockMode) {
            ORIENT_AUTO -> {
                requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_FULL_USER
                btnOrientLock.text = "Yön: Otomatik"
                physicalDeviceDeg = getDisplayRotationDegrees()
            }
            ORIENT_PORTRAIT_LOCK -> {
                requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
                btnOrientLock.text = "Yön: Dikey Kilit"
                physicalDeviceDeg = 0
            }
            ORIENT_LANDSCAPE_LOCK -> {
                requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
                btnOrientLock.text = "Yön: Yatay Kilit"
                physicalDeviceDeg = 90
            }
        }
        previewView.post {
            configurePreviewTransform(previewView.width, previewView.height)
            pushCurrentStreamOrientation(force = true)
        }
    }

    private fun configurePreviewTransform(viewWidth: Int, viewHeight: Int) {
        if (viewWidth <= 0 || viewHeight <= 0) return

        val displayRotDeg = getDisplayRotationDegrees()
        val (bufW, bufH) = streamer.getActiveWidthHeight()
        val bufferWidth = minOf(bufW, 1920).toFloat()
        val bufferHeight = minOf(bufH, 1080).toFloat()

        val matrix = Matrix()
        val viewRect = RectF(0f, 0f, viewWidth.toFloat(), viewHeight.toFloat())
        val centerX = viewRect.centerX()
        val centerY = viewRect.centerY()

        // TextureView's camera buffer is rotated to match portrait by default; adjust for current display rotation
        if (displayRotDeg == 90 || displayRotDeg == 270) {
            val bufferRect = RectF(0f, 0f, bufferHeight, bufferWidth)
            bufferRect.offset(centerX - bufferRect.centerX(), centerY - bufferRect.centerY())
            matrix.setRectToRect(viewRect, bufferRect, Matrix.ScaleToFit.FILL)
            val scale = minOf(viewHeight.toFloat() / bufferHeight, viewWidth.toFloat() / bufferWidth)
            matrix.postScale(scale, scale, centerX, centerY)
            matrix.postRotate((if (displayRotDeg == 90) 270f else 90f), centerX, centerY)
        } else {
            // Portrait (0 or 180): buffer displays naturally vertical as (bufferHeight x bufferWidth)
            val aspectW = bufferHeight
            val aspectH = bufferWidth
            val scaleX: Float
            val scaleY: Float
            val viewAspect = viewWidth.toFloat() / viewHeight.toFloat()
            val bufAspect = aspectW / aspectH
            if (viewAspect > bufAspect) {
                scaleX = bufAspect / viewAspect
                scaleY = 1f
            } else {
                scaleX = 1f
                scaleY = viewAspect / bufAspect
            }
            matrix.setScale(scaleX, scaleY, centerX, centerY)
            if (displayRotDeg == 180) {
                matrix.postRotate(180f, centerX, centerY)
            }
        }
        previewView.setTransform(matrix)
    }

    private fun setupButtons() {
        btnOrientLock.setOnClickListener {
            orientLockMode = (orientLockMode + 1) % 3
            applyOrientationLockMode()
        }
        findViewById<Button>(R.id.btnMode120).setOnClickListener {
            currentConfig = currentConfig.copy(width = 1920, height = 1080, fps = 120, bitrateKbps = 35000)
            restartCamera()
        }
        findViewById<Button>(R.id.btnMode4k).setOnClickListener {
            currentConfig = currentConfig.copy(width = 3840, height = 2160, fps = 30, bitrateKbps = 40000)
            restartCamera()
        }
        findViewById<Button>(R.id.btnMode60).setOnClickListener {
            currentConfig = currentConfig.copy(width = 1920, height = 1080, fps = 60, bitrateKbps = 20000)
            restartCamera()
        }
        findViewById<Button>(R.id.btnLens).setOnClickListener {
            val nextLens = ((currentConfig.lens.toInt() + 1) % 4).toByte()
            currentConfig = currentConfig.copy(lens = nextLens)
            restartCamera()
        }
        findViewById<Button>(R.id.btnTorch).setOnClickListener {
            torchEnabled = !torchEnabled
            streamer.applyCameraControl(Protocol.CameraControl(torchOn = torchEnabled))
        }
        findViewById<Button>(R.id.btnDim).setOnClickListener {
            dimOverlay.visibility = View.VISIBLE
            setScreenBrightness(0.01f)
        }
        dimOverlay.setOnClickListener {
            dimOverlay.visibility = View.GONE
            setScreenBrightness(WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE)
        }
    }

    private fun setScreenBrightness(value: Float) {
        val lp = window.attributes
        lp.screenBrightness = value
        window.attributes = lp
    }

    private fun updateIpDisplay() {
        val ips = LanDiscovery.getLocalIpv4Addresses()
        tvIpInfo.text = if (ips.isNotEmpty()) {
            "Wi-Fi IP: ${ips.joinToString(" / ")} : ${Protocol.DEFAULT_STREAM_PORT}  |  USB: ADB"
        } else {
            "USB (ADB) Hazır — Port ${Protocol.DEFAULT_STREAM_PORT}"
        }
    }

    private fun ensurePermissionAndStart() {
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            ActivityCompat.requestPermissions(this, arrayOf(Manifest.permission.CAMERA), 100)
        } else {
            restartCamera()
        }
    }

    private fun restartCamera() {
        if (!surfaceReady) return
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return
        streamer.start(currentConfig, previewView.surfaceTexture)
        updateIpDisplay()
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == 100 && grantResults.firstOrNull() == PackageManager.PERMISSION_GRANTED) {
            restartCamera()
        } else {
            tvStatus.text = "Kamera izni gerekli!"
        }
    }

    override fun onDestroy() {
        super.onDestroy()
        orientationListener?.disable()
        discovery.stop()
        server.stop()
        streamer.stopThread()
    }
}
