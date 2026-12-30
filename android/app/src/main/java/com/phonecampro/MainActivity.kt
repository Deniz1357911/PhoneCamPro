package com.phonecampro

import android.Manifest
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.os.Bundle
import android.view.TextureView
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat

class MainActivity : AppCompatActivity() {

    private lateinit var previewView: TextureView
    private lateinit var tvStatus: TextView
    private lateinit var tvIpInfo: TextView
    private lateinit var dimOverlay: View

    private lateinit var streamer: CameraStreamer
    private lateinit var server: StreamServer
    private lateinit var discovery: LanDiscovery

    private var currentConfig = Protocol.StreamConfig(
        width = 1920,
        height = 1080,
        fps = 120,
        codec = Protocol.CODEC_H264,
        lens = Protocol.LENS_BACK_MAIN,
        bitrateKbps = 35000
    )
    private var torchEnabled = false
    private var surfaceReady = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)

        previewView = findViewById(R.id.previewView)
        tvStatus = findViewById(R.id.tvStatus)
        tvIpInfo = findViewById(R.id.tvIpInfo)
        dimOverlay = findViewById(R.id.dimOverlay)

        server = StreamServer(
            onClientConnected = { remoteIp ->
                runOnUiThread {
                    tvStatus.text = "PC Bağlandı ($remoteIp) — ${currentConfig.width}x${currentConfig.height} @ ${currentConfig.fps} FPS"
                }
            },
            onClientDisconnected = {
                runOnUiThread {
                    tvStatus.text = "PC bağlantısı bekleniyor (USB veya Wi-Fi)..."
                }
            },
            onConfigReceived = { cfg ->
                runOnUiThread {
                    currentConfig = cfg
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
                currentConfig = negotiated
                server.updateActiveConfig(negotiated, caps)
            },
            onStatusLog = { msg ->
                runOnUiThread { tvStatus.text = msg }
            }
        )

        discovery = LanDiscovery { streamer.queryCapabilities() }

        setupButtons()
        updateIpDisplay()

        previewView.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int) {
                surfaceReady = true
                ensurePermissionAndStart()
            }

            override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) {}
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

    private fun setupButtons() {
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
        discovery.stop()
        server.stop()
        streamer.stopThread()
    }
}
