#include "camera_host.h"
#include "../../common/shm_frame_buffer.h"
#include <sstream>
#include <iomanip>

namespace phonecam {

static constexpr wchar_t kAppRegKey[] = L"SOFTWARE\\PhoneCamPro";
static constexpr wchar_t kRegNameVal[] = L"FriendlyName";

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

std::wstring SystemCameraHost::GetSavedSystemCameraName() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kAppRegKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return L"";
    }
    wchar_t buf[128] = {};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    LONG rc = RegQueryValueExW(hKey, kRegNameVal, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb);
    RegCloseKey(hKey);
    if (rc == ERROR_SUCCESS && type == REG_SZ) return buf;
    return L"";
}

bool SystemCameraHost::IsSystemCameraPresentInMF(std::wstring* outMatchedName) {
    std::wstring saved = GetSavedSystemCameraName();
    if (saved.empty()) saved = L"HD Pro USB Camera";

    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 1))) return false;
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    if (FAILED(MFEnumDeviceSources(attrs.Get(), &devices, &count))) return false;

    bool found = false;
    for (UINT32 i = 0; i < count; ++i) {
        WCHAR* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len)) && name) {
            std::wstring n(name);
            if (!found && n.find(saved) != std::wstring::npos) {
                found = true;
                if (outMatchedName) *outMatchedName = n;
            }
            CoTaskMemFree(name);
        }
        devices[i]->Release();
    }
    CoTaskMemFree(devices);
    return found;
}

bool SystemCameraHost::RemoveSystemWideCamera(std::wstring* outError) {
    std::wstring prevName = GetSavedSystemCameraName();
    if (prevName.empty()) prevName = L"HD Pro USB Camera";

    ComPtr<IMFVirtualCamera> vcam;
    HRESULT hr = MFCreateVirtualCamera(
        MFVirtualCameraType_SoftwareCameraSource,
        MFVirtualCameraLifetime_System,
        MFVirtualCameraAccess_AllUsers,
        prevName.c_str(),
        kPhoneCamClsidStr,
        nullptr, 0, &vcam);

    if (SUCCEEDED(hr) && vcam) {
        vcam->Stop();
        vcam->Remove();
        vcam->Shutdown();
    }

    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kAppRegKey);
    if (FAILED(hr) && outError) {
        *outError = L"Eski sistem kamerası kaldırılırken uyarı: " + FormatHr(hr);
    }
    return true;
}

bool SystemCameraHost::InstallSystemWideCamera(const std::wstring& friendlyName, std::wstring* outError) {
    std::wstring name = friendlyName.empty() ? L"HD Pro USB Camera" : friendlyName;

    // Remove previous persistent camera if renamed
    std::wstring oldName = GetSavedSystemCameraName();
    if (!oldName.empty() && oldName != name) {
        ComPtr<IMFVirtualCamera> oldCam;
        if (SUCCEEDED(MFCreateVirtualCamera(
                MFVirtualCameraType_SoftwareCameraSource,
                MFVirtualCameraLifetime_System,
                MFVirtualCameraAccess_AllUsers,
                oldName.c_str(),
                kPhoneCamClsidStr,
                nullptr, 0, &oldCam)) && oldCam)
        {
            oldCam->Stop();
            oldCam->Remove();
            oldCam->Shutdown();
        }
    }

    ComPtr<IMFVirtualCamera> vcam;
    HRESULT hr = MFCreateVirtualCamera(
        MFVirtualCameraType_SoftwareCameraSource,
        MFVirtualCameraLifetime_System,
        MFVirtualCameraAccess_AllUsers,
        name.c_str(),
        kPhoneCamClsidStr,
        nullptr, 0, &vcam);

    if (FAILED(hr) || !vcam) {
        if (outError) {
            *outError = L"Sistem geneli kamera oluşturulamadı (HRESULT " + FormatHr(hr) + L").";
        }
        return false;
    }

    hr = vcam->Start(nullptr);
    if (FAILED(hr)) {
        vcam->Shutdown();
        if (outError) {
            *outError = L"Sistem geneli kamera başlatılamadı (HRESULT " + FormatHr(hr) + L").";
        }
        return false;
    }

    // Do NOT call Stop()/Remove() — Shutdown() releases our local proxy while keeping the
    // System + AllUsers camera permanently registered in Windows Device Manager & all browsers!
    vcam->Shutdown();

    // Persist friendly name for future detection / rename / uninstall
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kAppRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, kRegNameVal, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(name.c_str()),
            static_cast<DWORD>((name.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
    }
    return true;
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
            *outError = L"Kamera bileşeni (PhoneCamSource.dll) henüz sisteme kayıtlı değil. Lütfen 'Sürücüyü Kaydet' butonuna tıklayın.";
        }
        return false;
    }

    // Prefer the persistent System + AllUsers camera (visible in Opera, Edge, Chrome, Google Meet, UWP!)
    std::wstring matchedName;
    if (IsSystemCameraPresentInMF(&matchedName)) {
        m_friendlyName = matchedName;
        m_isSystemWide = true;
        m_running = true;
        return true;
    }

    // Fallback: Session-scoped camera if user registered DLL via regsvr32 only
    std::wstring name = friendlyName.empty() ? L"HD Pro USB Camera" : friendlyName;
    HRESULT hr = MFCreateVirtualCamera(
        MFVirtualCameraType_SoftwareCameraSource,
        MFVirtualCameraLifetime_Session,
        MFVirtualCameraAccess_CurrentUser,
        name.c_str(),
        kPhoneCamClsidStr,
        nullptr, 0, &m_vcam);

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
            *outError = L"Sistem kamerası başlatılamadı (HRESULT " + FormatHr(hr) + L").";
        }
        return false;
    }

    m_friendlyName = name;
    m_isSystemWide = false;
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
    m_isSystemWide = false;
}

} // namespace phonecam
