#include "network_client.h"
#include <algorithm>
#include <cstring>
#include <sstream>

namespace phonecam {

NetworkClient::NetworkClient() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
}

NetworkClient::~NetworkClient() {
    Disconnect();
    StopDiscovery();
    WSACleanup();
}

void NetworkClient::SetCallbacks(VideoPacketCallback onVideo, HelloCallback onHello, StatusCallback onStatus, OrientationCallback onOrientation) {
    m_onVideo       = std::move(onVideo);
    m_onHello       = std::move(onHello);
    m_onStatus      = std::move(onStatus);
    m_onOrientation = std::move(onOrientation);
}

std::wstring NetworkClient::FindAdbPath() {
    // 1. Check alongside PhoneCamPro.exe (.\adb.exe or .\tools\adb.exe)
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::wstring dir(exePath);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir = dir.substr(0, slash);
            std::wstring candidates[] = {
                dir + L"\\adb.exe",
                dir + L"\\tools\\adb.exe",
                dir + L"\\platform-tools\\adb.exe"
            };
            for (const auto& c : candidates) {
                if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
            }
        }
    }

    // 2. Check PATH via SearchPathW
    wchar_t found[MAX_PATH] = {};
    if (SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        return found;
    }

    // 3. Check standard Android SDK locations
    wchar_t localAppData[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
        std::wstring p = std::wstring(localAppData) + L"\\Android\\Sdk\\platform-tools\\adb.exe";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }

    const wchar_t* commonPaths[] = {
        L"C:\\Android\\platform-tools\\adb.exe",
        L"C:\\platform-tools\\adb.exe",
        L"C:\\Program Files\\Android\\platform-tools\\adb.exe"
    };
    for (const auto* p : commonPaths) {
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) return p;
    }

    return L"";
}

void NetworkClient::StartDiscovery() {
    if (m_discRunning.exchange(true)) return;
    m_discThread = std::thread(&NetworkClient::DiscoveryLoop, this);
}

void NetworkClient::StopDiscovery() {
    if (!m_discRunning.exchange(false)) return;
    if (m_discThread.joinable()) m_discThread.join();
}

void NetworkClient::DiscoveryLoop() {
    SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp == INVALID_SOCKET) return;

    BOOL reuse = TRUE;
    setsockopt(udp, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    DWORD timeoutMs = 400;
    setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DEFAULT_DISCOVERY_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(udp, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(udp);
        return;
    }

    char buf[512];
    while (m_discRunning.load(std::memory_order_acquire)) {
        sockaddr_in sender{};
        int senderLen = sizeof(sender);
        int n = recvfrom(udp, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&sender), &senderLen);
        if (n > 0) {
            buf[n] = '\0';
            // Expected beacon format: "PHONECAM|<deviceName>|<port>|<caps>"
            std::string msg(buf, static_cast<size_t>(n));
            if (msg.rfind("PHONECAM|", 0) == 0) {
                char ipStr[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, &sender.sin_addr, ipStr, sizeof(ipStr));

                std::vector<std::string> parts;
                std::stringstream ss(msg);
                std::string tok;
                while (std::getline(ss, tok, '|')) parts.push_back(tok);

                if (parts.size() >= 3) {
                    DiscoveredPhone phone{};
                    phone.deviceName = parts[1];
                    phone.ipAddress  = ipStr;
                    phone.port       = static_cast<uint16_t>(std::atoi(parts[2].c_str()));
                    if (phone.port == 0) phone.port = DEFAULT_STREAM_PORT;
                    if (parts.size() >= 4) {
                        phone.capabilities = static_cast<uint32_t>(std::strtoul(parts[3].c_str(), nullptr, 10));
                    }
                    phone.lastSeenMs = GetTickCount64();

                    std::lock_guard<std::mutex> lock(m_discMutex);
                    auto it = std::find_if(m_discovered.begin(), m_discovered.end(),
                        [&](const DiscoveredPhone& d) { return d.ipAddress == phone.ipAddress; });
                    if (it != m_discovered.end()) {
                        *it = phone;
                    } else {
                        m_discovered.push_back(phone);
                    }
                }
            }
        }

        // Prune stale beacons (> 6 seconds old)
        uint64_t now = GetTickCount64();
        std::lock_guard<std::mutex> lock(m_discMutex);
        m_discovered.erase(
            std::remove_if(m_discovered.begin(), m_discovered.end(),
                [now](const DiscoveredPhone& d) { return (now - d.lastSeenMs) > 6000; }),
            m_discovered.end());
    }

    closesocket(udp);
}

std::vector<DiscoveredPhone> NetworkClient::GetDiscoveredPhones() {
    std::lock_guard<std::mutex> lock(m_discMutex);
    return m_discovered;
}

bool NetworkClient::ConnectUsb(uint16_t port, std::wstring* outError) {
    std::wstring adbPath = FindAdbPath();
    if (adbPath.empty()) {
        if (outError) {
            *outError = L"adb.exe bulunamadı. Android Platform-Tools'u kurun veya adb.exe dosyasını PhoneCamPro.exe yanındaki tools\\ klasörüne koyun. Alternatif olarak telefondan USB İnternet Paylaşımı (RNDIS) veya Wi-Fi IP ile bağlanabilirsiniz.";
        }
        return false;
    }

    // Run: adb forward tcp:<port> tcp:<port>
    std::wstring cmd = L"\"" + adbPath + L"\" forward tcp:" + std::to_wstring(port) +
                       L" tcp:" + std::to_wstring(port);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        if (outError) *outError = L"adb.exe çalıştırılamadı.";
        return false;
    }

    WaitForSingleObject(pi.hProcess, 5000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exitCode != 0) {
        if (outError) {
            *outError = L"USB cihazı bulunamadı (adb forward başarısız). Telefonda USB Hata Ayıklama (USB Debugging) açık olduğundan ve PC iznini onayladığınızdan emin olun.";
        }
        return false;
    }

    return ConnectTcp("127.0.0.1", port, true, outError);
}

bool NetworkClient::ConnectTcp(const std::string& host, uint16_t port, bool isUsb, std::wstring* outError) {
    Disconnect();

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        if (outError) *outError = L"Hedef IP adresi çözümlenemedi.";
        return false;
    }

    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        if (outError) *outError = L"TCP soketi oluşturulamadı.";
        return false;
    }

    // Non-blocking connect with 3-second timeout
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    int rc = connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);

    if (rc == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK) {
            closesocket(s);
            if (outError) *outError = L"Telefona bağlanılamadı. Telefon uygulamasının açık olduğundan emin olun.";
            return false;
        }
        fd_set wfds{};
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        timeval tv{ 3, 0 };
        int sel = select(0, nullptr, &wfds, nullptr, &tv);
        int soErr = 0;
        int soLen = sizeof(soErr);
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen);
        if (sel <= 0 || soErr != 0) {
            closesocket(s);
            if (outError) *outError = L"Bağlantı zaman aşımına uğradı. Telefonda PhoneCamPro uygulamasının çalıştığından emin olun.";
            return false;
        }
    }

    // Restore blocking mode + tune for low-latency high-bitrate video
    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    int rcvBuf = 4 * 1024 * 1024; // 4 MB buffer for 4K / 120fps bursts
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));

    DWORD rcvTimeout = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));

    {
        std::lock_guard<std::mutex> lock(m_sockMutex);
        m_sock = s;
    }

    m_rxRunning.store(true, std::memory_order_release);
    m_connected.store(true, std::memory_order_release);

    std::string ep = host + ":" + portStr;
    {
        std::lock_guard<std::mutex> sl(m_statsMutex);
        m_stats = StreamStats{};
        m_stats.connected = true;
        m_stats.isUsb = isUsb;
        m_stats.remoteEndpoint = ep;
    }

    m_rxThread = std::thread(&NetworkClient::ReceiveLoop, this, s, ep, isUsb);
    return true;
}

void NetworkClient::Disconnect() {
    m_rxRunning.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_sockMutex);
        if (m_sock != INVALID_SOCKET) {
            shutdown(m_sock, SD_BOTH);
            closesocket(m_sock);
            m_sock = INVALID_SOCKET;
        }
    }
    if (m_rxThread.joinable()) {
        m_rxThread.join();
    }
    m_connected.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> sl(m_statsMutex);
        m_stats.connected = false;
        m_stats.rxFps = 0.0;
        m_stats.bitrateMbps = 0.0;
    }
}

bool NetworkClient::RecvExact(SOCKET s, void* buf, size_t len, const std::atomic<bool>& running) {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < len && running.load(std::memory_order_acquire)) {
        int n = recv(s, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
        } else if (n == 0) {
            return false; // Peer closed cleanly
        } else {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) continue;
            return false;
        }
    }
    return got == len;
}

void NetworkClient::ReceiveLoop(SOCKET sock, std::string endpoint, bool isUsb) {
    if (m_onStatus) {
        std::wstring msg = isUsb ? L"USB bağlantısı kuruldu" : L"Yerel ağ bağlantısı kuruldu";
        m_onStatus(true, msg);
    }

    std::vector<uint8_t> payloadBuf;
    uint64_t windowStartMs = GetTickCount64();
    uint64_t windowBytes = 0;
    uint64_t windowFrames = 0;

    while (m_rxRunning.load(std::memory_order_acquire)) {
        PacketHeader hdr{};
        if (!RecvExact(sock, &hdr, sizeof(hdr), m_rxRunning)) {
            break;
        }

        if (hdr.magic != PACKET_MAGIC || hdr.payloadSize > (32u * 1024u * 1024u)) {
            break; // Stream desync / corrupt header
        }

        if (hdr.payloadSize > 0) {
            if (payloadBuf.size() < hdr.payloadSize) {
                payloadBuf.resize(hdr.payloadSize);
            }
            if (!RecvExact(sock, payloadBuf.data(), hdr.payloadSize, m_rxRunning)) {
                break;
            }
        }

        windowBytes += sizeof(hdr) + hdr.payloadSize;

        if (hdr.type == PKT_HELLO && hdr.payloadSize >= sizeof(HelloPayload)) {
            HelloPayload hello{};
            std::memcpy(&hello, payloadBuf.data(), sizeof(hello));
            hello.deviceName[sizeof(hello.deviceName) - 1] = '\0';
            {
                std::lock_guard<std::mutex> sl(m_statsMutex);
                m_stats.deviceName    = hello.deviceName;
                m_stats.width         = hello.activeConfig.width;
                m_stats.height        = hello.activeConfig.height;
                m_stats.configuredFps = hello.activeConfig.fps;
                m_stats.codec         = static_cast<CodecType>(hello.activeConfig.codec);
            }
            if (m_onHello) m_onHello(hello);
        } else if (hdr.type == PKT_VIDEO_FRAME && hdr.payloadSize > 0) {
            ++windowFrames;
            if (m_onVideo) {
                m_onVideo(hdr, payloadBuf.data());
            }
        } else if (hdr.type == PKT_ORIENTATION && hdr.payloadSize >= sizeof(uint16_t)) {
            uint16_t rotDeg = 0;
            std::memcpy(&rotDeg, payloadBuf.data(), sizeof(uint16_t));
            if (m_onOrientation) m_onOrientation(rotDeg);
        } else if (hdr.type == PKT_PING) {
            SendPacket(PKT_PONG, 0, 0, nullptr, 0);
        }

        uint64_t nowMs = GetTickCount64();
        uint64_t elapsedMs = nowMs - windowStartMs;
        if (elapsedMs >= 500) {
            double sec = static_cast<double>(elapsedMs) / 1000.0;
            double fps = static_cast<double>(windowFrames) / sec;
            double mbps = (static_cast<double>(windowBytes) * 8.0) / (sec * 1000000.0);
            {
                std::lock_guard<std::mutex> sl(m_statsMutex);
                m_stats.rxFps = fps;
                m_stats.bitrateMbps = mbps;
                m_stats.totalFrames += windowFrames;
            }
            windowStartMs = nowMs;
            windowBytes = 0;
            windowFrames = 0;
        }
    }

    m_connected.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> sl(m_statsMutex);
        m_stats.connected = false;
        m_stats.rxFps = 0.0;
        m_stats.bitrateMbps = 0.0;
    }

    if (m_onStatus) {
        m_onStatus(false, L"Bağlantı kesildi");
    }
}

bool NetworkClient::SendPacket(PacketType type, uint8_t codec, uint16_t flags, const void* payload, uint32_t payloadSize) {
    std::lock_guard<std::mutex> lock(m_sockMutex);
    if (m_sock == INVALID_SOCKET) return false;

    PacketHeader hdr{};
    hdr.magic       = PACKET_MAGIC;
    hdr.type        = static_cast<uint8_t>(type);
    hdr.codec       = codec;
    hdr.flags       = flags;
    hdr.payloadSize = payloadSize;
    hdr.timestampUs = static_cast<int64_t>(GetTickCount64()) * 1000LL;

    std::vector<uint8_t> buf(sizeof(hdr) + payloadSize);
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    if (payload && payloadSize > 0) {
        std::memcpy(buf.data() + sizeof(hdr), payload, payloadSize);
    }

    size_t sent = 0;
    while (sent < buf.size()) {
        int n = send(m_sock, reinterpret_cast<const char*>(buf.data() + sent),
                     static_cast<int>(buf.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool NetworkClient::SendConfig(const StreamConfigPayload& cfg) {
    return SendPacket(PKT_SET_CONFIG, cfg.codec, 0, &cfg, sizeof(cfg));
}

bool NetworkClient::SendCameraControl(const CameraControlPayload& ctrl) {
    return SendPacket(PKT_CAMERA_CTRL, 0, 0, &ctrl, sizeof(ctrl));
}

bool NetworkClient::SendRequestIdr() {
    return SendPacket(PKT_REQUEST_IDR, 0, 0, nullptr, 0);
}

StreamStats NetworkClient::GetStats() {
    std::lock_guard<std::mutex> sl(m_statsMutex);
    return m_stats;
}

} // namespace phonecam
