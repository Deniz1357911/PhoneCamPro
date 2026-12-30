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

    // Starts the Windows 11 system camera under the given custom hardware-style friendly name
    bool Start(const std::wstring& friendlyName, std::wstring* outError = nullptr);
    void Stop();

    bool IsRunning() const { return m_running; }
    std::wstring GetFriendlyName() const { return m_friendlyName; }

private:
    ComPtr<IMFVirtualCamera> m_vcam;
    std::wstring m_friendlyName;
    bool m_running = false;
};

} // namespace phonecam
