#include "camera_host.h"
#include "../../common/shm_frame_buffer.h"
#include <sstream>
#include <iomanip>

namespace phonecam {

static std::wstring FormatHr(HRESULT hr) {
    std::wostringstream oss;
    oss << L"0x" << std::hex << std::uppercase << std::setw(8) << std::setfill(L'0')
        << static_cast<unsigned long>(hr);
    return oss.str();
}

bool SystemCameraHost::IsWindows11CameraSupported() {
    BOOL supported = FALSE;
    HRESULT hr = MFIsVirtualCameraTypeSupported(MFVirtualCameraType_SoftwareCameraSource, &supported);
    return SUCCEEDED(hr) && supported != FALSE;
}

bool SystemCameraHost::IsSourceDllRegistered(std::wstring* outDllPath) {
    std::wstring keyPath = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + kPhoneCamClsidStr + L"\\InprocServer32";
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t buf[MAX_PATH] = {};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    LONG rc = RegQueryValueExW(hKey, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb);
    RegCloseKey(hKey);

    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return false;
    }
    if (outDllPath) *outDllPath = buf;
    return GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES;
}

bool SystemCameraHost::Start(const std::wstring& friendlyName, std::wstring* outError) {
    Stop();

    if (!IsWindows11CameraSupported()) {
        if (outError) {
            *outError = L"Bu sistemde Windows 11 Media Foundation kamera altyapısı desteklenmiyor.";
        }
        return false;
    }

    std::wstring dllPath;
    if (!IsSourceDllRegistered(&dllPath)) {
        if (outError) {
            *outError = L"Kamera bileşeni (PhoneCamSource.dll) henüz sisteme kayıtlı değil. Lütfen 'Sürücüyü Kaydet' butonuna tıklayın (veya scripts\\register_camera.bat dosyasını yönetici olarak çalıştırın).";
        }
        return false;
    }

    std::wstring name = friendlyName.empty() ? L"HD Pro USB Camera" : friendlyName;

    HRESULT hr = MFCreateVirtualCamera(
        MFVirtualCameraType_SoftwareCameraSource,
        MFVirtualCameraLifetime_Session,
        MFVirtualCameraAccess_CurrentUser,
        name.c_str(),
        kPhoneCamClsidStr,
        nullptr,
        0,
        &m_vcam);

    if (FAILED(hr) || !m_vcam) {
        if (outError) {
            *outError = L"Sistem kamerası oluşturulamadı (HRESULT " + FormatHr(hr) + L").";
        }
        return false;
    }

    hr = m_vcam->Start(nullptr);
    if (FAILED(hr)) {
        m_vcam->Shutdown();
        m_vcam.Reset();
        if (outError) {
            *outError = L"Sistem kamerası başlatılamadı (HRESULT " + FormatHr(hr) +
                        L"). DLL yolu FrameServer tarafından okunabilir olmalıdır (" + dllPath + L").";
        }
        return false;
    }

    m_friendlyName = name;
    m_running = true;
    return true;
}

void SystemCameraHost::Stop() {
    if (m_vcam) {
        m_vcam->Stop();
        m_vcam->Remove();
        m_vcam->Shutdown();
        m_vcam.Reset();
    }
    m_running = false;
}

} // namespace phonecam
