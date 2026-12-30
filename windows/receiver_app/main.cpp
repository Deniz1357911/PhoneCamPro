#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shellapi.h>
#include <d3d11.h>
#include <d3d10.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../../common/protocol.h"
#include "../../common/shm_frame_buffer.h"
#include "camera_host.h"
#include "d3d11_preview.h"
#include "mf_decoder.h"
#include "network_client.h"

#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace phonecam;
using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT WM_APP_STATUS = WM_APP + 1;
constexpr UINT_PTR TIMER_RENDER    = 1;
constexpr UINT_PTR TIMER_UI_UPDATE = 2;

enum ControlIds {
    ID_EDIT_CAM_NAME   = 1001,
    ID_BTN_CAM_TOGGLE  = 1002,
    ID_BTN_REGISTER    = 1003,
    ID_BTN_CONNECT_USB = 1004,
    ID_COMBO_DISCOVER  = 1005,
    ID_EDIT_IP         = 1006,
    ID_BTN_CONNECT_LAN = 1007,
    ID_COMBO_MODE      = 1008,
    ID_COMBO_CODEC     = 1009,
    ID_COMBO_BITRATE   = 1010,
    ID_COMBO_LENS      = 1011,
    ID_CHK_TORCH       = 1012,
    ID_BTN_APPLY_CFG   = 1013,
    ID_BTN_REQ_IDR     = 1014,
    ID_BTN_TEST_SIGNAL = 1015,
    ID_COMBO_ORIENT    = 1016,
    ID_CHK_MIRROR      = 1017,
};

struct ModePreset {
    const wchar_t* label;
    uint16_t width;
    uint16_t height;
    uint16_t fps;
    uint32_t defaultBitrateKbps;
};

static constexpr ModePreset kPresets[] = {
    { L"1080p @ 120 FPS (Ultra Akıcı)",  1920, 1080, 120, 35000 },
    { L"4K (2160p) @ 30 FPS (Ultra HD)", 3840, 2160,  30, 40000 },
    { L"1080p @ 60 FPS (Standart HD)",   1920, 1080,  60, 20000 },
    { L"1080p @ 30 FPS",                 1920, 1080,  30, 12000 },
    { L"720p @ 60 FPS",                  1280,  720,  60, 10000 },
};

static constexpr uint32_t kBitratesMbps[] = { 15, 25, 40, 60 };

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

// Fast NV12 rotation (0/90/180/270 deg clockwise) + optional horizontal mirror
void TransformNV12(
    const uint8_t* srcY, uint32_t srcYStride,
    const uint8_t* srcUV, uint32_t srcUVStride,
    uint32_t srcW, uint32_t srcH,
    uint16_t rotDeg, bool mirror,
    std::vector<uint8_t>& outBuf,
    uint32_t& outW, uint32_t& outH)
{
    rotDeg = static_cast<uint16_t>((rotDeg / 90u) * 90u) % 360u;
    const bool swapDim = (rotDeg == 90u || rotDeg == 270u);
    outW = swapDim ? srcH : srcW;
    outH = swapDim ? srcW : srcH;

    const size_t ySize  = static_cast<size_t>(outW) * outH;
    const size_t uvSize = static_cast<size_t>(outW) * (outH / 2u);
    outBuf.resize(ySize + uvSize);

    uint8_t* dstY  = outBuf.data();
    uint8_t* dstUV = dstY + ySize;

    // 1. Y plane
    if (rotDeg == 0u) {
        for (uint32_t y = 0; y < srcH; ++y) {
            const uint8_t* sRow = srcY + static_cast<size_t>(y) * srcYStride;
            uint8_t* dRow = dstY + static_cast<size_t>(y) * outW;
            if (!mirror) {
                std::memcpy(dRow, sRow, srcW);
            } else {
                for (uint32_t x = 0; x < srcW; ++x) dRow[outW - 1u - x] = sRow[x];
            }
        }
    } else if (rotDeg == 180u) {
        for (uint32_t y = 0; y < srcH; ++y) {
            const uint8_t* sRow = srcY + static_cast<size_t>(y) * srcYStride;
            uint8_t* dRow = dstY + static_cast<size_t>(outH - 1u - y) * outW;
            if (!mirror) {
                for (uint32_t x = 0; x < srcW; ++x) dRow[outW - 1u - x] = sRow[x];
            } else {
                std::memcpy(dRow, sRow, srcW);
            }
        }
    } else if (rotDeg == 90u) {
        // 90 deg CW: (x, y) -> (srcH - 1 - y, x)  [cache-tiled 16x16]
        constexpr uint32_t TILE = 16;
        for (uint32_t by = 0; by < srcH; by += TILE) {
            const uint32_t yEnd = std::min(by + TILE, srcH);
            for (uint32_t bx = 0; bx < srcW; bx += TILE) {
                const uint32_t xEnd = std::min(bx + TILE, srcW);
                for (uint32_t y = by; y < yEnd; ++y) {
                    const uint8_t* sRow = srcY + static_cast<size_t>(y) * srcYStride;
                    const uint32_t dx = mirror ? y : (outW - 1u - y);
                    for (uint32_t x = bx; x < xEnd; ++x) {
                        dstY[static_cast<size_t>(x) * outW + dx] = sRow[x];
                    }
                }
            }
        }
    } else {
        // 270 deg CW (90 CCW): (x, y) -> (y, srcW - 1 - x)
        constexpr uint32_t TILE = 16;
        for (uint32_t by = 0; by < srcH; by += TILE) {
            const uint32_t yEnd = std::min(by + TILE, srcH);
            for (uint32_t bx = 0; bx < srcW; bx += TILE) {
                const uint32_t xEnd = std::min(bx + TILE, srcW);
                for (uint32_t y = by; y < yEnd; ++y) {
                    const uint8_t* sRow = srcY + static_cast<size_t>(y) * srcYStride;
                    const uint32_t dx = mirror ? (outW - 1u - y) : y;
                    for (uint32_t x = bx; x < xEnd; ++x) {
                        dstY[static_cast<size_t>(outH - 1u - x) * outW + dx] = sRow[x];
                    }
                }
            }
        }
    }

    // 2. UV plane (interleaved uint16_t U,V pairs: srcW/2 x srcH/2 -> outW/2 x outH/2)
    const uint32_t sUvW = srcW / 2u;
    const uint32_t sUvH = srcH / 2u;
    const uint32_t dUvW = outW / 2u;
    const uint32_t dUvH = outH / 2u;

    if (rotDeg == 0u) {
        for (uint32_t y = 0; y < sUvH; ++y) {
            const uint16_t* sRow = reinterpret_cast<const uint16_t*>(srcUV + static_cast<size_t>(y) * srcUVStride);
            uint16_t* dRow = reinterpret_cast<uint16_t*>(dstUV + static_cast<size_t>(y) * outW);
            if (!mirror) {
                std::memcpy(dRow, sRow, outW);
            } else {
                for (uint32_t x = 0; x < sUvW; ++x) dRow[dUvW - 1u - x] = sRow[x];
            }
        }
    } else if (rotDeg == 180u) {
        for (uint32_t y = 0; y < sUvH; ++y) {
            const uint16_t* sRow = reinterpret_cast<const uint16_t*>(srcUV + static_cast<size_t>(y) * srcUVStride);
            uint16_t* dRow = reinterpret_cast<uint16_t*>(dstUV + static_cast<size_t>(dUvH - 1u - y) * outW);
            if (!mirror) {
                for (uint32_t x = 0; x < sUvW; ++x) dRow[dUvW - 1u - x] = sRow[x];
            } else {
                std::memcpy(dRow, sRow, outW);
            }
        }
    } else if (rotDeg == 90u) {
        for (uint32_t y = 0; y < sUvH; ++y) {
            const uint16_t* sRow = reinterpret_cast<const uint16_t*>(srcUV + static_cast<size_t>(y) * srcUVStride);
            const uint32_t dx = mirror ? y : (dUvW - 1u - y);
            for (uint32_t x = 0; x < sUvW; ++x) {
                uint16_t* dRow = reinterpret_cast<uint16_t*>(dstUV + static_cast<size_t>(x) * outW);
                dRow[dx] = sRow[x];
            }
        }
    } else {
        for (uint32_t y = 0; y < sUvH; ++y) {
            const uint16_t* sRow = reinterpret_cast<const uint16_t*>(srcUV + static_cast<size_t>(y) * srcUVStride);
            const uint32_t dx = mirror ? (dUvW - 1u - y) : y;
            for (uint32_t x = 0; x < sUvW; ++x) {
                uint16_t* dRow = reinterpret_cast<uint16_t*>(dstUV + static_cast<size_t>(dUvH - 1u - x) * outW);
                dRow[dx] = sRow[x];
            }
        }
    }
}

class PhoneCamApp {
public:
    bool Init(HINSTANCE hInst) {
        m_hInst = hInst;
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION);

        // Create dedicated D3D11 device for Media Foundation DXVA hardware decoding
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                &fl, 1, D3D11_SDK_VERSION, &m_decodeD3dDevice, nullptr, nullptr)))
        {
            ComPtr<ID3D10Multithread> mt;
            if (SUCCEEDED(m_decodeD3dDevice.As(&mt))) {
                mt->SetMultithreadProtected(TRUE);
            }
        }

        m_shmWriter.Open();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProcStatic;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = CreateSolidBrush(RGB(22, 24, 30));
        wc.lpszClassName = L"PhoneCamProMainWindow";
        RegisterClassExW(&wc);

        WNDCLASSEXW pwc{};
        pwc.cbSize = sizeof(pwc);
        pwc.lpfnWndProc = DefWindowProcW;
        pwc.hInstance = hInst;
        pwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        pwc.hbrBackground = CreateSolidBrush(RGB(14, 16, 22));
        pwc.lpszClassName = L"PhoneCamProPreviewPane";
        RegisterClassExW(&pwc);

        m_hwnd = CreateWindowExW(
            0, wc.lpszClassName, L"PhoneCamPro — Yüksek Hızlı Sistem Kamerası (1080p120 / 4K30)",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 1340, 840,
            nullptr, nullptr, hInst, this);
        if (!m_hwnd) return false;

        // Enable Windows 11 dark titlebar
        BOOL darkMode = TRUE;
        DwmSetWindowAttribute(m_hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkMode, sizeof(darkMode));

        CreateControls();
        LayoutControls();

        m_preview.Initialize(m_previewHwnd);

        // Setup network callbacks
        m_net.SetCallbacks(
            [this](const PacketHeader& hdr, const uint8_t* data) { OnVideoPacket(hdr, data); },
            [this](const HelloPayload& hello) { OnHelloPacket(hello); },
            [this](bool connected, const std::wstring& msg) { OnNetworkStatus(connected, msg); },
            [this](uint16_t rotDeg) { m_phoneRotationDeg.store(rotDeg % 360u, std::memory_order_relaxed); }
        );
        m_net.StartDiscovery();

        SetTimer(m_hwnd, TIMER_RENDER, 16, nullptr);     // ~60 Hz preview refresh
        SetTimer(m_hwnd, TIMER_UI_UPDATE, 400, nullptr); // Telemetry + LAN discovery refresh

        ShowWindow(m_hwnd, SW_SHOW);
        UpdateWindow(m_hwnd);

        // Auto-start system camera if COM DLL is already registered
        if (SystemCameraHost::IsSourceDllRegistered()) {
            ToggleCamera();
        }

        return true;
    }

    int Run() {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

    void Shutdown() {
        StopTestSignal();
        m_net.Disconnect();
        m_net.StopDiscovery();
        m_camHost.Stop();
        {
            std::lock_guard<std::mutex> lock(m_decoderMutex);
            m_decoder.Shutdown();
        }
        m_shmWriter.Close();
        m_preview.Shutdown();
        m_decodeD3dDevice.Reset();
        if (m_uiFont) { DeleteObject(m_uiFont); m_uiFont = nullptr; }
        if (m_boldFont) { DeleteObject(m_boldFont); m_boldFont = nullptr; }
        if (m_bgBrush) { DeleteObject(m_bgBrush); m_bgBrush = nullptr; }
        if (m_panelBrush) { DeleteObject(m_panelBrush); m_panelBrush = nullptr; }
        MFShutdown();
        CoUninitialize();
    }

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        PhoneCamApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<PhoneCamApp*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->m_hwnd = hwnd;
        } else {
            self = reinterpret_cast<PhoneCamApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->HandleMessage(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_SIZE:
            LayoutControls();
            return 0;

        case WM_TIMER:
            if (wp == TIMER_RENDER) {
                m_preview.Render();
            } else if (wp == TIMER_UI_UPDATE) {
                UpdateStatusAndDiscovery();
            }
            return 0;

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, RGB(230, 234, 242));
            SetBkColor(hdc, RGB(22, 24, 30));
            SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(m_bgBrush);
        }

        case WM_COMMAND:
            HandleCommand(LOWORD(wp), HIWORD(wp));
            return 0;

        case WM_APP_STATUS: {
            std::wstring text;
            {
                std::lock_guard<std::mutex> lock(m_statusMutex);
                text = m_lastStatusMsg;
            }
            SetWindowTextW(m_lblStatus, text.c_str());
            UpdateButtons();
            return 0;
        }

        case WM_DESTROY:
            KillTimer(m_hwnd, TIMER_RENDER);
            KillTimer(m_hwnd, TIMER_UI_UPDATE);
            Shutdown();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(m_hwnd, msg, wp, lp);
    }

    HWND AddLabel(const wchar_t* text, bool bold = false) {
        HWND h = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                                 0, 0, 100, 20, m_hwnd, nullptr, m_hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? m_boldFont : m_uiFont), TRUE);
        return h;
    }

    HWND AddButton(const wchar_t* text, int id) {
        HWND h = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                 0, 0, 100, 32, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);
        return h;
    }

    HWND AddCombo(int id) {
        HWND h = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                 0, 0, 100, 220, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_hInst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);
        return h;
    }

    void CreateControls() {
        m_uiFont = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        m_boldFont = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        m_bgBrush = CreateSolidBrush(RGB(22, 24, 30));
        m_panelBrush = CreateSolidBrush(RGB(30, 33, 42));

        // Left: D3D11 Preview + Telemetry bar
        m_previewHwnd = CreateWindowExW(WS_EX_CLIENTEDGE, L"PhoneCamProPreviewPane", L"",
            WS_CHILD | WS_VISIBLE, 0, 0, 640, 480, m_hwnd, nullptr, m_hInst, nullptr);
        m_lblTelemetry = AddLabel(L"Sistem Kamerası: Kapalı  |  Bağlantı: Bekleniyor  |  0.0 FPS  |  0.0 Mbps", false);
        m_lblStatus = AddLabel(L"Hazır. Önce 'Sürücüyü Kaydet' yapın (bir kez), ardından telefonunuzu USB veya Wi-Fi ile bağlayın.", false);

        // Right Panel: Section 1 - Windows 11 System Camera
        m_secCam = AddLabel(L"1. Windows 11 Sistem Kamerası", true);
        m_lblCamName = AddLabel(L"Cihaz Adı (Uygulamalarda görünecek ad):");
        m_editCamName = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"HD Pro USB Camera",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 200, 28, m_hwnd,
            reinterpret_cast<HMENU>(ID_EDIT_CAM_NAME), m_hInst, nullptr);
        SendMessageW(m_editCamName, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);

        m_btnCamToggle = AddButton(L"Kamerayı Başlat", ID_BTN_CAM_TOGGLE);
        m_btnRegister  = AddButton(L"Sürücüyü Kaydet", ID_BTN_REGISTER);

        // Section 2 - Connection (USB / LAN)
        m_secConn = AddLabel(L"2. Telefon Bağlantısı (USB / Yerel Ağ)", true);
        m_btnConnectUsb = AddButton(L"USB ile Bağlan (ADB - En Düşük Gecikme)", ID_BTN_CONNECT_USB);
        m_lblDiscover = AddLabel(L"Yerel Ağda Bulunan Telefonlar (Otomatik):");
        m_comboDiscover = AddCombo(ID_COMBO_DISCOVER);
        SendMessageW(m_comboDiscover, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"(Ağda cihaz aranıyor...)"));
        SendMessageW(m_comboDiscover, CB_SETCURSEL, 0, 0);

        m_lblIp = AddLabel(L"Manuel IP Adresi (Wi-Fi / USB Tethering):");
        m_editIp = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"192.168.1.100",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 200, 28, m_hwnd,
            reinterpret_cast<HMENU>(ID_EDIT_IP), m_hInst, nullptr);
        SendMessageW(m_editIp, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);
        m_btnConnectLan = AddButton(L"Wi-Fi / IP Bağlan", ID_BTN_CONNECT_LAN);

        // Section 3 - Video Quality & Camera Controls
        m_secVideo = AddLabel(L"3. Çözünürlük ve Kamera Ayarları", true);
        m_lblMode = AddLabel(L"Çözünürlük ve FPS Modu:");
        m_comboMode = AddCombo(ID_COMBO_MODE);
        for (const auto& p : kPresets) {
            SendMessageW(m_comboMode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p.label));
        }
        SendMessageW(m_comboMode, CB_SETCURSEL, 0, 0); // Default: 1080p @ 120 FPS

        m_lblCodec = AddLabel(L"Codec ve Bitrate:");
        m_comboCodec = AddCombo(ID_COMBO_CODEC);
        SendMessageW(m_comboCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264 (Düşük Gecikme)"));
        SendMessageW(m_comboCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC / H.265"));
        SendMessageW(m_comboCodec, CB_SETCURSEL, 0, 0);

        m_comboBitrate = AddCombo(ID_COMBO_BITRATE);
        SendMessageW(m_comboBitrate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"15 Mbps"));
        SendMessageW(m_comboBitrate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"25 Mbps"));
        SendMessageW(m_comboBitrate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"40 Mbps"));
        SendMessageW(m_comboBitrate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60 Mbps"));
        SendMessageW(m_comboBitrate, CB_SETCURSEL, 2, 0); // Default 40 Mbps for 1080p120 / 4K30

        m_lblLens = AddLabel(L"Kamera Lensi:");
        m_comboLens = AddCombo(ID_COMBO_LENS);
        SendMessageW(m_comboLens, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Arka Ana Kamera"));
        SendMessageW(m_comboLens, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Ön Kamera (Selfie)"));
        SendMessageW(m_comboLens, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Arka Geniş Açı"));
        SendMessageW(m_comboLens, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Arka Telefoto"));
        SendMessageW(m_comboLens, CB_SETCURSEL, 0, 0);

        m_lblOrient = AddLabel(L"Yön / Döndürme Kilidi:");
        m_comboOrient = AddCombo(ID_COMBO_ORIENT);
        SendMessageW(m_comboOrient, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Otomatik (Telefondan)"));
        SendMessageW(m_comboOrient, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Dikey Kilitli (90°)"));
        SendMessageW(m_comboOrient, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Dikey Ters Kilitli (270°)"));
        SendMessageW(m_comboOrient, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Yatay Kilitli (0°)"));
        SendMessageW(m_comboOrient, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Yatay Ters Kilitli (180°)"));
        SendMessageW(m_comboOrient, CB_SETCURSEL, 0, 0);

        m_chkTorch = CreateWindowExW(0, L"BUTTON", L"Flaş / Işık Açık",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 180, 26, m_hwnd,
            reinterpret_cast<HMENU>(ID_CHK_TORCH), m_hInst, nullptr);
        SendMessageW(m_chkTorch, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);
        SetWindowTheme(m_chkTorch, L"", L"");

        m_chkMirror = CreateWindowExW(0, L"BUTTON", L"Ayna (Yatay Çevir)",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 180, 26, m_hwnd,
            reinterpret_cast<HMENU>(ID_CHK_MIRROR), m_hInst, nullptr);
        SendMessageW(m_chkMirror, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);
        SetWindowTheme(m_chkMirror, L"", L"");

        m_btnApplyCfg   = AddButton(L"Ayarları Uygula", ID_BTN_APPLY_CFG);
        m_btnReqIdr     = AddButton(L"Kare Tazele (IDR)", ID_BTN_REQ_IDR);
        m_btnTestSignal = AddButton(L"Test Sinyali Başlat (Telefonsuz)", ID_BTN_TEST_SIGNAL);
    }

    void LayoutControls() {
        RECT rc{};
        GetClientRect(m_hwnd, &rc);
        int W = rc.right - rc.left;
        int H = rc.bottom - rc.top;
        if (W < 400 || H < 300) return;

        const int pad = 14;
        const int panelW = 396;
        const int leftW = std::max(300, W - panelW - pad * 3);
        const int bottomBarH = 60;
        const int prevH = std::max(200, H - bottomBarH - pad * 2);

        MoveWindow(m_previewHwnd, pad, pad, leftW, prevH, TRUE);
        m_preview.Resize(static_cast<uint32_t>(leftW), static_cast<uint32_t>(prevH));

        MoveWindow(m_lblTelemetry, pad, pad + prevH + 8, leftW, 22, TRUE);
        MoveWindow(m_lblStatus, pad, pad + prevH + 34, leftW, 22, TRUE);

        int x = pad * 2 + leftW;
        int y = pad;
        auto place = [&](HWND h, int hgt, int gap = 6) {
            MoveWindow(h, x, y, panelW, hgt, TRUE);
            y += hgt + gap;
        };

        // Section 1
        place(m_secCam, 24, 4);
        place(m_lblCamName, 22, 2);
        place(m_editCamName, 28, 8);
        int halfW = (panelW - 8) / 2;
        MoveWindow(m_btnCamToggle, x, y, halfW, 34, TRUE);
        MoveWindow(m_btnRegister, x + halfW + 8, y, halfW, 34, TRUE);
        y += 34 + 16;

        // Section 2
        place(m_secConn, 24, 6);
        place(m_btnConnectUsb, 34, 8);
        place(m_lblDiscover, 22, 2);
        place(m_comboDiscover, 28, 8);
        place(m_lblIp, 22, 2);
        MoveWindow(m_editIp, x, y, panelW - 154, 28, TRUE);
        MoveWindow(m_btnConnectLan, x + panelW - 146, y - 1, 146, 30, TRUE);
        y += 30 + 16;

        // Section 3
        place(m_secVideo, 24, 4);
        place(m_lblMode, 22, 2);
        place(m_comboMode, 28, 8);
        place(m_lblCodec, 22, 2);
        MoveWindow(m_comboCodec, x, y, panelW - 118, 28, TRUE);
        MoveWindow(m_comboBitrate, x + panelW - 110, y, 110, 28, TRUE);
        y += 28 + 8;

        place(m_lblLens, 22, 2);
        place(m_comboLens, 28, 8);
        place(m_lblOrient, 22, 2);
        place(m_comboOrient, 28, 8);

        MoveWindow(m_chkTorch, x, y, halfW, 24, TRUE);
        MoveWindow(m_chkMirror, x + halfW + 8, y, halfW, 24, TRUE);
        y += 24 + 10;

        MoveWindow(m_btnApplyCfg, x, y, halfW, 34, TRUE);
        MoveWindow(m_btnReqIdr, x + halfW + 8, y, halfW, 34, TRUE);
        y += 34 + 12;

        place(m_btnTestSignal, 34, 4);
    }

    void SetStatusText(const std::wstring& msg) {
        {
            std::lock_guard<std::mutex> lock(m_statusMutex);
            m_lastStatusMsg = msg;
        }
        PostMessageW(m_hwnd, WM_APP_STATUS, 0, 0);
    }

    void UpdateButtons() {
        SetWindowTextW(m_btnCamToggle, m_camHost.IsRunning() ? L"Kamerayı Durdur" : L"Kamerayı Başlat");
        EnableWindow(m_editCamName, !m_camHost.IsRunning());
        SetWindowTextW(m_btnConnectLan, m_net.IsConnected() ? L"Bağlantıyı Kes" : L"Wi-Fi / IP Bağlan");
        SetWindowTextW(m_btnTestSignal, m_testRunning.load() ? L"Test Sinyalini Durdur" : L"Test Sinyali Başlat (Telefonsuz)");
    }

    void ToggleCamera() {
        if (m_camHost.IsRunning()) {
            m_camHost.Stop();
            SetStatusText(L"Sistem kamerası durduruldu.");
        } else {
            wchar_t nameBuf[128] = {};
            GetWindowTextW(m_editCamName, nameBuf, 128);
            std::wstring err;
            if (m_camHost.Start(nameBuf, &err)) {
                SetStatusText(L"Sistem kamerası aktif: \"" + m_camHost.GetFriendlyName() +
                              L"\" (Discord, Zoom, Chrome ve Windows Kamera'dan seçebilirsiniz).");
            } else {
                SetStatusText(err);
                MessageBoxW(m_hwnd, err.c_str(), L"PhoneCamPro — Kamera Başlatılamadı", MB_ICONWARNING | MB_OK);
            }
        }
        UpdateButtons();
    }

    void RunRegisterScript() {
        // Stop local session camera first so DLL isn't locked if upgrading
        if (m_camHost.IsRunning()) m_camHost.Stop();

        wchar_t exePath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);

        wchar_t nameBuf[128] = {};
        GetWindowTextW(m_editCamName, nameBuf, 128);
        std::wstring camName = (wcslen(nameBuf) > 0) ? nameBuf : L"HD Pro USB Camera";
        std::wstring params = L"--register-driver \"" + camName + L"\"";

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask  = SEE_MASK_NOCLOSEPROCESS;
        sei.hwnd   = m_hwnd;
        sei.lpVerb = L"runas";
        sei.lpFile = exePath;
        sei.lpParameters = params.c_str();
        sei.nShow  = SW_HIDE;

        if (!ShellExecuteExW(&sei)) {
            DWORD err = GetLastError();
            if (err == ERROR_CANCELLED) {
                SetStatusText(L"Yönetici izni iptal edildi. Sürücü kaydedilmedi.");
            } else {
                SetStatusText(L"Yönetici izni başlatılamadı (Hata: " + std::to_wstring(err) + L").");
            }
            return;
        }

        SetStatusText(L"Sistem geneli kamera (tüm tarayıcılar için AllUsers) kaydediliyor...");
        if (sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 20000);
            DWORD exitCode = 1;
            GetExitCodeProcess(sei.hProcess, &exitCode);
            CloseHandle(sei.hProcess);

            if (exitCode == 0 && SystemCameraHost::IsSourceDllRegistered()) {
                ToggleCamera();
                SetStatusText(L"Sistem geneli kamera kaydedildi! Google Meet / tarayıcı sekmesini yenileyip kamerayı seçebilirsiniz.");
                return;
            }
        }
        SetStatusText(L"Sürücü kaydı tamamlanamadı. Lütfen diğer kamera uygulamalarını kapatıp tekrar deneyin.");
    }

    StreamConfigPayload BuildSelectedConfig() {
        int modeIdx = static_cast<int>(SendMessageW(m_comboMode, CB_GETCURSEL, 0, 0));
        if (modeIdx < 0 || modeIdx >= static_cast<int>(std::size(kPresets))) modeIdx = 0;
        const auto& preset = kPresets[modeIdx];

        int codecIdx = static_cast<int>(SendMessageW(m_comboCodec, CB_GETCURSEL, 0, 0));
        int brIdx    = static_cast<int>(SendMessageW(m_comboBitrate, CB_GETCURSEL, 0, 0));
        int lensIdx  = static_cast<int>(SendMessageW(m_comboLens, CB_GETCURSEL, 0, 0));
        if (brIdx < 0 || brIdx >= static_cast<int>(std::size(kBitratesMbps))) brIdx = 2;

        StreamConfigPayload cfg{};
        cfg.width       = preset.width;
        cfg.height      = preset.height;
        cfg.fps         = preset.fps;
        cfg.codec       = (codecIdx == 1) ? CODEC_HEVC : CODEC_H264;
        cfg.lens        = static_cast<uint8_t>(std::max(0, lensIdx));
        cfg.bitrateKbps = kBitratesMbps[brIdx] * 1000u;
        cfg.rotationDeg = 0;
        return cfg;
    }

    void ApplySelectedConfig() {
        if (!m_net.IsConnected()) {
            SetStatusText(L"Ayar uygulamak için önce telefona bağlanın.");
            return;
        }
        auto cfg = BuildSelectedConfig();
        m_net.SendConfig(cfg);

        CameraControlPayload ctrl{};
        ctrl.zoomRatio = 1.0f;
        ctrl.exposureComp = 0;
        ctrl.torchOn = (SendMessageW(m_chkTorch, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
        ctrl.autoFocus = 1;
        ctrl.focusDistance = 0.0f;
        m_net.SendCameraControl(ctrl);

        SetStatusText(L"Ayarlar telefona gönderildi: " +
                      std::to_wstring(cfg.width) + L"x" + std::to_wstring(cfg.height) +
                      L" @ " + std::to_wstring(cfg.fps) + L" FPS");
    }

    void HandleCommand(int id, int notify) {
        switch (id) {
        case ID_BTN_CAM_TOGGLE:
            ToggleCamera();
            break;

        case ID_BTN_REGISTER:
            RunRegisterScript();
            break;

        case ID_BTN_CONNECT_USB: {
            StopTestSignal();
            std::wstring err;
            SetStatusText(L"USB (ADB) üzerinden bağlanılıyor...");
            if (m_net.ConnectUsb(DEFAULT_STREAM_PORT, &err)) {
                ApplySelectedConfig();
            } else {
                SetStatusText(err);
                MessageBoxW(m_hwnd, err.c_str(), L"USB Bağlantı Hatası", MB_ICONWARNING);
            }
            UpdateButtons();
            break;
        }

        case ID_COMBO_DISCOVER:
            if (notify == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(m_comboDiscover, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < static_cast<int>(m_lastDiscovered.size())) {
                    std::wstring ipW = Utf8ToWide(m_lastDiscovered[sel].ipAddress);
                    SetWindowTextW(m_editIp, ipW.c_str());
                }
            }
            break;

        case ID_BTN_CONNECT_LAN: {
            if (m_net.IsConnected()) {
                m_net.Disconnect();
                m_shmWriter.SetConnected(false);
                m_preview.ClearFrame();
                SetStatusText(L"Bağlantı kesildi.");
                UpdateButtons();
                break;
            }
            StopTestSignal();
            wchar_t ipBuf[128] = {};
            GetWindowTextW(m_editIp, ipBuf, 128);
            std::string ip = WideToUtf8(ipBuf);
            std::wstring err;
            if (m_net.ConnectTcp(ip, DEFAULT_STREAM_PORT, false, &err)) {
                ApplySelectedConfig();
            } else {
                SetStatusText(err);
                MessageBoxW(m_hwnd, err.c_str(), L"Wi-Fi Bağlantı Hatası", MB_ICONWARNING);
            }
            UpdateButtons();
            break;
        }

        case ID_COMBO_ORIENT:
            if (notify == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(m_comboOrient, CB_GETCURSEL, 0, 0));
                m_orientMode.store(sel, std::memory_order_relaxed);
            }
            break;

        case ID_CHK_MIRROR: {
            bool on = (SendMessageW(m_chkMirror, BM_GETCHECK, 0, 0) == BST_CHECKED);
            m_mirrorEnabled.store(on, std::memory_order_relaxed);
            break;
        }

        case ID_BTN_APPLY_CFG:
        case ID_CHK_TORCH:
            ApplySelectedConfig();
            break;

        case ID_BTN_REQ_IDR:
            if (m_net.IsConnected()) {
                m_net.SendRequestIdr();
                SetStatusText(L"Telefondan yeni keyframe (IDR) istendi.");
            }
            break;

        case ID_BTN_TEST_SIGNAL:
            if (m_testRunning.load()) StopTestSignal();
            else StartTestSignal();
            UpdateButtons();
            break;
        }
    }

    void OnHelloPacket(const HelloPayload& hello) {
        std::lock_guard<std::mutex> lock(m_decoderMutex);
        m_activeCodec  = static_cast<CodecType>(hello.activeConfig.codec);
        m_activeWidth  = hello.activeConfig.width;
        m_activeHeight = hello.activeConfig.height;
        m_activeFps    = std::max<uint32_t>(1u, hello.activeConfig.fps);
        m_phoneRotationDeg.store(hello.activeConfig.rotationDeg % 360u, std::memory_order_relaxed);
        m_decoderNeedsReset = true;

        std::wstring dev = Utf8ToWide(hello.deviceName);
        SetStatusText(L"Bağlandı: " + dev + L" (" + std::to_wstring(m_activeWidth) + L"x" +
                      std::to_wstring(m_activeHeight) + L" @ " + std::to_wstring(m_activeFps) + L" FPS)");
    }

    uint16_t ResolveActiveRotationDeg() const {
        int mode = m_orientMode.load(std::memory_order_relaxed);
        switch (mode) {
        case 1: return 90;
        case 2: return 270;
        case 3: return 0;
        case 4: return 180;
        default: return m_phoneRotationDeg.load(std::memory_order_relaxed);
        }
    }

    void OnVideoPacket(const PacketHeader& hdr, const uint8_t* data) {
        std::lock_guard<std::mutex> lock(m_decoderMutex);

        CodecType pktCodec = (hdr.codec == CODEC_HEVC) ? CODEC_HEVC : CODEC_H264;
        if (m_decoderNeedsReset || pktCodec != m_decoderCodec) {
            uint32_t w = m_activeWidth  ? m_activeWidth  : 1920;
            uint32_t h = m_activeHeight ? m_activeHeight : 1080;
            uint32_t f = m_activeFps    ? m_activeFps    : 60;
            m_decoder.Initialize(pktCodec, w, h, f, m_decodeD3dDevice.Get());
            m_decoderCodec = pktCodec;
            m_decoderNeedsReset = false;
        }

        const bool isKey = (hdr.flags & FRAME_FLAG_KEYFRAME) != 0;
        const int64_t pts100ns = hdr.timestampUs * 10LL;

        m_decoder.DecodeFrame(data, hdr.payloadSize, pts100ns, isKey,
            [this](const DecodedNV12Frame& frame) {
                if (frame.width > 0 && frame.height > 0) {
                    const uint16_t rotDeg = ResolveActiveRotationDeg();
                    const bool mirror = m_mirrorEnabled.load(std::memory_order_relaxed);

                    if (rotDeg == 0u && !mirror) {
                        m_decodedWidth.store(frame.width, std::memory_order_relaxed);
                        m_decodedHeight.store(frame.height, std::memory_order_relaxed);
                        m_shmWriter.PublishNV12(
                            frame.yPlane, frame.yStride,
                            frame.uvPlane, frame.uvStride,
                            frame.width, frame.height,
                            m_activeFps, frame.timestamp100ns);
                        m_preview.SubmitNV12(
                            frame.yPlane, frame.yStride,
                            frame.uvPlane, frame.uvStride,
                            frame.width, frame.height);
                    } else {
                        uint32_t outW = 0, outH = 0;
                        TransformNV12(
                            frame.yPlane, frame.yStride,
                            frame.uvPlane, frame.uvStride,
                            frame.width, frame.height,
                            rotDeg, mirror, m_rotScratch, outW, outH);
                        const uint8_t* outY  = m_rotScratch.data();
                        const uint8_t* outUV = outY + static_cast<size_t>(outW) * outH;
                        m_decodedWidth.store(outW, std::memory_order_relaxed);
                        m_decodedHeight.store(outH, std::memory_order_relaxed);
                        m_shmWriter.PublishNV12(outY, outW, outUV, outW, outW, outH, m_activeFps, frame.timestamp100ns);
                        m_preview.SubmitNV12(outY, outW, outUV, outW, outW, outH);
                    }
                }
            });
    }

    void OnNetworkStatus(bool connected, const std::wstring& msg) {
        if (!connected) {
            m_shmWriter.SetConnected(false);
            m_preview.ClearFrame();
        }
        SetStatusText(msg);
    }

    void StartTestSignal() {
        if (m_testRunning.exchange(true)) return;
        if (m_net.IsConnected()) m_net.Disconnect();

        auto cfg = BuildSelectedConfig();
        uint32_t w = cfg.width;
        uint32_t h = cfg.height;
        uint32_t fps = cfg.fps;

        m_testThread = std::thread([this, w, h, fps]() {
            std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3 / 2);
            uint8_t* yPlane  = nv12.data();
            uint8_t* uvPlane = yPlane + static_cast<size_t>(w) * h;

            HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            const LONGLONG interval100ns = 10000000LL / std::max(1u, fps);
            uint64_t frameNum = 0;

            m_decodedWidth.store(w, std::memory_order_relaxed);
            m_decodedHeight.store(h, std::memory_order_relaxed);

            // Pre-fill SMPTE-style color bars
            struct YuvColor { uint8_t y, u, v; };
            static constexpr YuvColor kBars[8] = {
                { 235, 128, 128 }, // White
                { 210,  16, 146 }, // Yellow
                { 170, 166,  16 }, // Cyan
                { 145,  54,  34 }, // Green
                { 106, 202, 222 }, // Magenta
                {  81,  90, 240 }, // Red
                {  41, 240, 110 }, // Blue
                {  16, 128, 128 }, // Black
            };

            while (m_testRunning.load(std::memory_order_acquire)) {
                uint32_t offset = static_cast<uint32_t>((frameNum * 8) % w);
                for (uint32_t r = 0; r < h; ++r) {
                    uint8_t* row = yPlane + static_cast<size_t>(r) * w;
                    for (uint32_t c = 0; c < w; ++c) {
                        uint32_t bar = (((c + offset) * 8) / w) & 7u;
                        row[c] = kBars[bar].y;
                    }
                }
                const uint32_t uvRows = h / 2;
                for (uint32_t r = 0; r < uvRows; ++r) {
                    uint8_t* row = uvPlane + static_cast<size_t>(r) * w;
                    for (uint32_t c = 0; c < w; c += 2) {
                        uint32_t bar = (((c + offset) * 8) / w) & 7u;
                        row[c]     = kBars[bar].u;
                        row[c + 1] = kBars[bar].v;
                    }
                }

                // Moving white sweep bar at bottom to verify 120fps / 30fps smoothness visually
                uint32_t sweepX = static_cast<uint32_t>((frameNum * 16) % (w - 80));
                for (uint32_t r = h - 40; r < h - 10; ++r) {
                    std::memset(yPlane + static_cast<size_t>(r) * w + sweepX, 240, 80);
                }

                m_shmWriter.PublishNV12(yPlane, w, uvPlane, w, w, h, fps, MFGetSystemTime());
                m_preview.SubmitNV12(yPlane, w, uvPlane, w, w, h);
                ++frameNum;

                if (hTimer) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -interval100ns;
                    SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(hTimer, 100);
                } else {
                    Sleep(std::max<DWORD>(1, static_cast<DWORD>(1000 / fps)));
                }
            }

            if (hTimer) CloseHandle(hTimer);
            m_shmWriter.SetConnected(false);
            m_preview.ClearFrame();
        });

        SetStatusText(L"Test sinyali çalışıyor (" + std::to_wstring(w) + L"x" + std::to_wstring(h) +
                      L" @ " + std::to_wstring(fps) + L" FPS). Şimdi Windows Kamera / Discord / Chrome'da seçtiğiniz kamerayı test edebilirsiniz!");
    }

    void StopTestSignal() {
        if (!m_testRunning.exchange(false)) return;
        if (m_testThread.joinable()) m_testThread.join();
    }

    void UpdateStatusAndDiscovery() {
        // Update telemetry string
        auto st = m_net.GetStats();
        std::wostringstream oss;
        oss << L"Sistem Kamerası: "
            << (m_camHost.IsRunning() ? (L"AKTİF (" + m_camHost.GetFriendlyName() + L")") : L"Kapalı")
            << L"  |  ";

        if (m_testRunning.load()) {
            oss << L"Kaynak: Test Sinyali (" << m_decodedWidth.load() << L"x" << m_decodedHeight.load() << L")";
        } else if (st.connected) {
            oss << (st.isUsb ? L"USB" : L"Wi-Fi") << L": " << Utf8ToWide(st.deviceName.empty() ? st.remoteEndpoint : st.deviceName)
                << L"  |  " << m_decodedWidth.load() << L"x" << m_decodedHeight.load()
                << L"  |  " << std::fixed << std::setprecision(1) << st.rxFps << L" FPS"
                << L"  |  " << std::setprecision(1) << st.bitrateMbps << L" Mbps"
                << L"  |  " << (m_decoder.IsHardwareAccelerated() ? L"GPU DXVA" : L"CPU MF");
        } else {
            oss << L"Bağlantı: Bekleniyor (USB veya Wi-Fi)";
        }
        SetWindowTextW(m_lblTelemetry, oss.str().c_str());

        // Refresh LAN discovered phones dropdown if changed
        auto found = m_net.GetDiscoveredPhones();
        bool changed = (found.size() != m_lastDiscovered.size());
        if (!changed) {
            for (size_t i = 0; i < found.size(); ++i) {
                if (found[i].ipAddress != m_lastDiscovered[i].ipAddress ||
                    found[i].deviceName != m_lastDiscovered[i].deviceName) {
                    changed = true;
                    break;
                }
            }
        }
        if (changed) {
            m_lastDiscovered = found;
            SendMessageW(m_comboDiscover, CB_RESETCONTENT, 0, 0);
            if (found.empty()) {
                SendMessageW(m_comboDiscover, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"(Ağda cihaz aranıyor...)"));
            } else {
                for (const auto& p : found) {
                    std::wstring entry = Utf8ToWide(p.deviceName + " (" + p.ipAddress + ")");
                    SendMessageW(m_comboDiscover, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(entry.c_str()));
                }
                // Populate IP box automatically on first discovered phone
                if (!m_net.IsConnected()) {
                    SetWindowTextW(m_editIp, Utf8ToWide(found[0].ipAddress).c_str());
                }
            }
            SendMessageW(m_comboDiscover, CB_SETCURSEL, 0, 0);
        }
    }

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    HWND m_previewHwnd = nullptr;
    HFONT m_uiFont = nullptr;
    HFONT m_boldFont = nullptr;
    HBRUSH m_bgBrush = nullptr;
    HBRUSH m_panelBrush = nullptr;

    HWND m_lblTelemetry = nullptr, m_lblStatus = nullptr;
    HWND m_secCam = nullptr, m_lblCamName = nullptr, m_editCamName = nullptr;
    HWND m_btnCamToggle = nullptr, m_btnRegister = nullptr;
    HWND m_secConn = nullptr, m_btnConnectUsb = nullptr, m_lblDiscover = nullptr;
    HWND m_comboDiscover = nullptr, m_lblIp = nullptr, m_editIp = nullptr, m_btnConnectLan = nullptr;
    HWND m_secVideo = nullptr, m_lblMode = nullptr, m_comboMode = nullptr;
    HWND m_lblCodec = nullptr, m_comboCodec = nullptr, m_comboBitrate = nullptr;
    HWND m_lblLens = nullptr, m_comboLens = nullptr, m_lblOrient = nullptr, m_comboOrient = nullptr;
    HWND m_chkTorch = nullptr, m_chkMirror = nullptr;
    HWND m_btnApplyCfg = nullptr, m_btnReqIdr = nullptr, m_btnTestSignal = nullptr;

    ComPtr<ID3D11Device> m_decodeD3dDevice;
    SystemCameraHost m_camHost;
    ShmFrameWriter   m_shmWriter;
    D3D11Preview     m_preview;
    NetworkClient    m_net;

    std::mutex     m_decoderMutex;
    MfVideoDecoder m_decoder;
    CodecType      m_activeCodec = CODEC_H264;
    CodecType      m_decoderCodec = CODEC_H264;
    uint32_t       m_activeWidth = 1920;
    uint32_t       m_activeHeight = 1080;
    uint32_t       m_activeFps = 120;
    bool           m_decoderNeedsReset = true;
    std::atomic<uint32_t> m_decodedWidth{ 0 };
    std::atomic<uint32_t> m_decodedHeight{ 0 };
    std::atomic<uint16_t> m_phoneRotationDeg{ 0 };
    std::atomic<int>      m_orientMode{ 0 }; // 0=Auto, 1=90(Portrait), 2=270(PortraitRev), 3=0(Land), 4=180(LandRev)
    std::atomic<bool>     m_mirrorEnabled{ false };
    std::vector<uint8_t>  m_rotScratch;

    std::mutex   m_statusMutex;
    std::wstring m_lastStatusMsg;
    std::vector<DiscoveredPhone> m_lastDiscovered;

    std::atomic<bool> m_testRunning{ false };
    std::thread       m_testThread;
};

} // namespace

static void RunHiddenProcess(const std::wstring& cmdLine) {
    std::vector<wchar_t> buf(cmdLine.begin(), cmdLine.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static int PerformElevatedDriverRegistration(const std::wstring& friendlyName) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) dir = dir.substr(0, pos);

    std::wstring srcDll = dir + L"\\PhoneCamSource.dll";
    if (GetFileAttributesW(srcDll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        srcDll = dir + L"\\..\\build\\PhoneCamSource.dll";
    }
    if (GetFileAttributesW(srcDll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(nullptr, L"PhoneCamSource.dll bulunamadı!", L"PhoneCamPro — Kayıt Hatası", MB_ICONERROR);
        MFShutdown(); CoUninitialize();
        return 1;
    }

    // Remove existing system camera first so FrameServer releases PhoneCamSource.dll before overwriting
    SystemCameraHost::RemoveSystemWideCamera();
    Sleep(300);

    wchar_t progFiles[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"ProgramFiles", progFiles, MAX_PATH) == 0) {
        wcscpy_s(progFiles, L"C:\\Program Files");
    }
    std::wstring installDir = std::wstring(progFiles) + L"\\PhoneCamPro";
    std::wstring dstDll = installDir + L"\\PhoneCamSource.dll";
    CreateDirectoryW(installDir.c_str(), nullptr);
    CreateDirectoryW(kShmDirPath, nullptr);

    if (!CopyFileW(srcDll.c_str(), dstDll.c_str(), FALSE)) {
        DWORD err = GetLastError();
        std::wstring msg = L"PhoneCamSource.dll kopyalanamadı (Hata: " + std::to_wstring(err) +
                           L"). Tarayıcı veya başka bir uygulama kamerayı kullanıyorsa kapatıp tekrar deneyin.";
        MessageBoxW(nullptr, msg.c_str(), L"PhoneCamPro — Kayıt Hatası", MB_ICONERROR);
        MFShutdown(); CoUninitialize();
        return 2;
    }

    // Grant permissions using language-independent Windows SIDs:
    // *S-1-5-19 = LOCAL SERVICE (FrameServer), *S-1-15-2-1 = ALL APPLICATION PACKAGES, *S-1-5-32-545 = Builtin Users
    RunHiddenProcess(L"icacls \"" + installDir +
        L"\" /grant \"*S-1-5-19:(OI)(CI)RX\" /grant \"*S-1-15-2-1:(OI)(CI)RX\" /grant \"*S-1-5-32-545:(OI)(CI)RX\" /T /Q");
    RunHiddenProcess(L"icacls \"" + std::wstring(kShmDirPath) +
        L"\" /grant \"*S-1-5-32-545:(OI)(CI)M\" /grant \"*S-1-5-19:(OI)(CI)RX\" /grant \"*S-1-15-2-1:(OI)(CI)RX\" /T /Q");

    // Register COM DLL directly in-process
    HMODULE hMod = LoadLibraryW(dstDll.c_str());
    if (!hMod) {
        DWORD err = GetLastError();
        MessageBoxW(nullptr, (L"DLL yüklenemedi (Hata: " + std::to_wstring(err) + L").").c_str(),
                    L"PhoneCamPro — Kayıt Hatası", MB_ICONERROR);
        MFShutdown(); CoUninitialize();
        return 3;
    }
    typedef HRESULT(STDAPICALLTYPE* DllRegFn)();
    auto fn = reinterpret_cast<DllRegFn>(GetProcAddress(hMod, "DllRegisterServer"));
    HRESULT hr = fn ? fn() : E_FAIL;
    FreeLibrary(hMod);

    if (FAILED(hr)) {
        MessageBoxW(nullptr, L"DllRegisterServer başarısız oldu (Yönetici yetkisi gerekli).",
                    L"PhoneCamPro — Kayıt Hatası", MB_ICONERROR);
        MFShutdown(); CoUninitialize();
        return 4;
    }

    // Install persistent System + AllUsers camera (visible in Opera, Edge, Chrome, Google Meet, UWP, Discord, Zoom!)
    std::wstring err;
    if (!SystemCameraHost::InstallSystemWideCamera(friendlyName, &err)) {
        MessageBoxW(nullptr, err.c_str(), L"PhoneCamPro — Kamera Kayıt Hatası", MB_ICONERROR);
        MFShutdown(); CoUninitialize();
        return 5;
    }

    MFShutdown();
    CoUninitialize();
    return 0;
}

static int PerformElevatedDriverUnregistration() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);
    SystemCameraHost::RemoveSystemWideCamera();
    MFShutdown();
    CoUninitialize();
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (lpCmdLine) {
        if (wcsstr(lpCmdLine, L"--unregister-driver") != nullptr) {
            return PerformElevatedDriverUnregistration();
        }
        if (wcsstr(lpCmdLine, L"--register-driver") != nullptr) {
            std::wstring camName = L"HD Pro USB Camera";
            int argc = 0;
            LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
            if (argv) {
                for (int i = 1; i + 1 < argc; ++i) {
                    if (wcscmp(argv[i], L"--register-driver") == 0 && wcslen(argv[i + 1]) > 0) {
                        camName = argv[i + 1];
                        break;
                    }
                }
                LocalFree(argv);
            }
            return PerformElevatedDriverRegistration(camName);
        }
    }
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    PhoneCamApp app;
    if (!app.Init(hInst)) {
        return 1;
    }
    return app.Run();
}
