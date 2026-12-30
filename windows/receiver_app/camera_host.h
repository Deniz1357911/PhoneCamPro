#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <string>

namespace phonecam {

using Microsoft::WRL::ComPtr;

// Manages the Windows 11 Media Foundation System Camera lifetime
class SystemCameraHost {
public:
    SystemCameraHost() = default;
    ~SystemCameraHost() { Stop(); }

    SystemCameraHost(const SystemCameraHost&) = delete;
    SystemCameraHost& operator=(const SystemCameraHost&) = delete;

    static bool IsWindows11CameraSupported();
    static bool IsSourceDllRegistered(std::wstring* outDllPath = nullptr);
    static std::wstring GetSavedSystemCameraName();
    static bool IsSystemCameraPresentInMF(std::wstring* outMatchedName = nullptr);

    // Must be called elevated (Admin): registers persistent System + AllUsers camera
    // so sandboxed browsers (Chrome/Edge/Opera Google Meet, UWP apps, Discord, Zoom) can all see it!
    static bool InstallSystemWideCamera(const std::wstring& friendlyName, std::wstring* outError = nullptr);
    static bool RemoveSystemWideCamera(std::wstring* outError = nullptr);

    // Starts/attaches to the camera (prefers existing System-wide AllUsers camera; falls back to Session)
    bool Start(const std::wstring& friendlyName, std::wstring* outError = nullptr);
    void Stop();

    bool IsRunning() const { return m_running; }
    bool IsSystemWide() const { return m_isSystemWide; }
    std::wstring GetFriendlyName() const { return m_friendlyName; }

private:
    ComPtr<IMFVirtualCamera> m_vcam;
    std::wstring m_friendlyName;
    bool m_running = false;
    bool m_isSystemWide = false;
};

} // namespace phonecam
