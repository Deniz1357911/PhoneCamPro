#include "phonecam_source.h"
#include <new>
#include <string>

namespace phonecam {

std::atomic<long> g_dllRefCount{ 0 };
HMODULE g_hModule = nullptr;

class PhoneCamClassFactory final : public IClassFactory {
public:
    PhoneCamClassFactory() { g_dllRefCount.fetch_add(1, std::memory_order_relaxed); }
    ~PhoneCamClassFactory() { g_dllRefCount.fetch_sub(1, std::memory_order_relaxed); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;

        // If caller requests IMFActivate (standard FrameServer path)
        if (riid == IID_IMFActivate || riid == IID_IMFAttributes || riid == IID_IUnknown) {
            ComPtr<PhoneCamActivator> act;
            act.Attach(new (std::nothrow) PhoneCamActivator());
            if (!act) return E_OUTOFMEMORY;
            HRESULT hr = act->Initialize();
            if (FAILED(hr)) return hr;
            return act->QueryInterface(riid, ppv);
        }

        // Direct IMFMediaSource / IMFMediaSourceEx creation fallback
        ComPtr<PhoneCamMediaSource> src;
        src.Attach(new (std::nothrow) PhoneCamMediaSource());
        if (!src) return E_OUTOFMEMORY;
        HRESULT hr = src->Initialize(nullptr);
        if (FAILED(hr)) return hr;
        return src->QueryInterface(riid, ppv);
    }

    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        else g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    std::atomic<ULONG> m_refCount{ 1 };
};

} // namespace phonecam

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        phonecam::g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() {
    return phonecam::g_dllRefCount.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != phonecam::CLSID_PhoneCamSource) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    phonecam::PhoneCamClassFactory* factory = new (std::nothrow) phonecam::PhoneCamClassFactory();
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllRegisterServer() {
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(phonecam::g_hModule, modulePath, MAX_PATH) == 0) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    std::wstring clsidKeyPath = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + phonecam::kPhoneCamClsidStr;
    std::wstring inprocKeyPath = clsidKeyPath + L"\\InprocServer32";

    HKEY hClsidKey = nullptr;
    LONG status = RegCreateKeyExW(
        HKEY_LOCAL_MACHINE, clsidKeyPath.c_str(), 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hClsidKey, nullptr);
    if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);

    const wchar_t* desc = L"PhoneCamPro Media Foundation Camera Source";
    RegSetValueExW(hClsidKey, nullptr, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(desc),
        static_cast<DWORD>((wcslen(desc) + 1) * sizeof(wchar_t)));
    RegCloseKey(hClsidKey);

    HKEY hInprocKey = nullptr;
    status = RegCreateKeyExW(
        HKEY_LOCAL_MACHINE, inprocKeyPath.c_str(), 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hInprocKey, nullptr);
    if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);

    RegSetValueExW(hInprocKey, nullptr, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(modulePath),
        static_cast<DWORD>((wcslen(modulePath) + 1) * sizeof(wchar_t)));

    const wchar_t* threading = L"Both";
    RegSetValueExW(hInprocKey, L"ThreadingModel", 0, REG_SZ,
        reinterpret_cast<const BYTE*>(threading),
        static_cast<DWORD>((wcslen(threading) + 1) * sizeof(wchar_t)));
    RegCloseKey(hInprocKey);
    return S_OK;
}

STDAPI DllUnregisterServer() {
    std::wstring clsidKeyPath = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + phonecam::kPhoneCamClsidStr;
    LONG status = RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidKeyPath.c_str());
    if (status == ERROR_FILE_NOT_FOUND) return S_OK;
    return HRESULT_FROM_WIN32(status);
}
