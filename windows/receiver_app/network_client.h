#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../common/protocol.h"

namespace phonecam {

struct DiscoveredPhone {
    std::string deviceName;
    std::string ipAddress;
    uint16_t    port = DEFAULT_STREAM_PORT;
    uint32_t    capabilities = 0;
    uint64_t    lastSeenMs = 0;
};

struct StreamStats {
    bool        connected = false;
    bool        isUsb = false;
    std::string remoteEndpoint;
    std::string deviceName;
    uint32_t    width = 0;
    uint32_t    height = 0;
    uint32_t    configuredFps = 0;
    CodecType   codec = CODEC_H264;
    double      rxFps = 0.0;
    double      bitrateMbps = 0.0;
    uint64_t    totalFrames = 0;
};

class NetworkClient {
public:
    using VideoPacketCallback = std::function<void(const PacketHeader&, const uint8_t* payload)>;
    using HelloCallback       = std::function<void(const HelloPayload&)>;
    using StatusCallback      = std::function<void(bool connected, const std::wstring& message)>;
    using OrientationCallback = std::function<void(uint16_t rotationDeg)>;

    NetworkClient();
    ~NetworkClient();

    NetworkClient(const NetworkClient&) = delete;
    NetworkClient& operator=(const NetworkClient&) = delete;

    void SetCallbacks(VideoPacketCallback onVideo, HelloCallback onHello, StatusCallback onStatus, OrientationCallback onOrientation = nullptr);

    // UDP LAN discovery (port 55556)
    void StartDiscovery();
    void StopDiscovery();
    std::vector<DiscoveredPhone> GetDiscoveredPhones();

    // USB connection via `adb forward tcp:55555 tcp:55555` -> 127.0.0.1:55555
    bool ConnectUsb(uint16_t port = DEFAULT_STREAM_PORT, std::wstring* outError = nullptr);

    // LAN (or USB RNDIS tethering) TCP connection
    bool ConnectTcp(const std::string& host, uint16_t port = DEFAULT_STREAM_PORT, bool isUsb = false, std::wstring* outError = nullptr);

    void Disconnect();
    bool IsConnected() const { return m_connected.load(std::memory_order_acquire); }

    // Control messages PC -> Phone
    bool SendConfig(const StreamConfigPayload& cfg);
    bool SendCameraControl(const CameraControlPayload& ctrl);
    bool SendRequestIdr();

    StreamStats GetStats();
    static std::wstring FindAdbPath();

private:
    void DiscoveryLoop();
    void ReceiveLoop(SOCKET sock, std::string endpoint, bool isUsb);
    bool SendPacket(PacketType type, uint8_t codec, uint16_t flags, const void* payload, uint32_t payloadSize);
    static bool RecvExact(SOCKET s, void* buf, size_t len, const std::atomic<bool>& running);

    std::atomic<bool> m_discRunning{ false };
    std::thread       m_discThread;
    std::mutex        m_discMutex;
    std::vector<DiscoveredPhone> m_discovered;

    std::atomic<bool> m_rxRunning{ false };
    std::atomic<bool> m_connected{ false };
    std::thread       m_rxThread;
    std::mutex        m_sockMutex;
    SOCKET            m_sock = INVALID_SOCKET;

    VideoPacketCallback m_onVideo;
    HelloCallback       m_onHello;
    StatusCallback      m_onStatus;
    OrientationCallback m_onOrientation;

    std::mutex  m_statsMutex;
    StreamStats m_stats;
};

} // namespace phonecam
