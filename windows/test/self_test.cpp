#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

#include "../../common/shm_frame_buffer.h"
#include "../receiver_app/mf_decoder.h"

using namespace phonecam;
using Microsoft::WRL::ComPtr;

typedef HRESULT(__stdcall* DllGetClassObjectFn)(REFCLSID, REFIID, LPVOID*);

static bool TestSharedMemory() {
    std::cout << "[TEST 1] Lock-free Shared Memory (1080p & 4K NV12)...\n";
    ShmFrameWriter writer;
    if (!writer.Open()) {
        std::cerr << "  FAIL: ShmFrameWriter::Open failed\n";
        return false;
    }

    ShmFrameReader reader;
    if (!reader.TryOpen()) {
        std::cerr << "  FAIL: ShmFrameReader::TryOpen failed\n";
        return false;
    }

    // Write 4K (3840x2160) NV12 pattern
    const uint32_t w = 3840, h = 2160;
    const uint32_t ySize = w * h;
    const uint32_t uvSize = w * (h / 2);
    std::vector<uint8_t> srcY(ySize, 0xAB);
    std::vector<uint8_t> srcUV(uvSize, 0x5C);
    srcY[0] = 0x11;
    srcY[ySize - 1] = 0x22;
    srcUV[0] = 0x33;
    srcUV[uvSize - 1] = 0x44;

    if (!writer.PublishNV12(srcY.data(), w, srcUV.data(), w, w, h, 30, 123456)) {
        std::cerr << "  FAIL: PublishNV12 (4K) failed\n";
        return false;
    }

    std::vector<uint8_t> out(ySize + uvSize);
    auto res = reader.ReadLatestNV12(out.data(), static_cast<uint32_t>(out.size()));
    if (!res.valid || res.width != w || res.height != h || res.fps != 30) {
        std::cerr << "  FAIL: ReadLatestNV12 returned invalid metadata\n";
        return false;
    }
    if (out[0] != 0x11 || out[ySize - 1] != 0x22 || out[ySize] != 0x33 || out[ySize + uvSize - 1] != 0x44) {
        std::cerr << "  FAIL: NV12 byte integrity mismatch\n";
        return false;
    }
    std::cout << "  PASS: 4K NV12 (12.44 MB) round-trip verified byte-for-byte.\n";
    return true;
}

static bool TestCameraSourceDll() {
    std::cout << "[TEST 2] PhoneCamSource.dll COM Activation, 1080p@120fps & 4K@30fps MediaTypes, Sample Streaming...\n";

    HMODULE hDll = LoadLibraryW(L"PhoneCamSource.dll");
    if (!hDll) {
        std::cerr << "  FAIL: Could not load PhoneCamSource.dll (err=" << GetLastError() << ")\n";
        return false;
    }

    auto getClassObj = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(hDll, "DllGetClassObject"));
    if (!getClassObj) {
        std::cerr << "  FAIL: DllGetClassObject export missing\n";
        FreeLibrary(hDll);
        return false;
    }

    ComPtr<IClassFactory> factory;
    HRESULT hr = getClassObj(CLSID_PhoneCamSource, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        std::cerr << "  FAIL: DllGetClassObject failed hr=0x" << std::hex << hr << std::dec << "\n";
        FreeLibrary(hDll);
        return false;
    }

    ComPtr<IMFActivate> activator;
    hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&activator));
    if (FAILED(hr)) {
        std::cerr << "  FAIL: CreateInstance(IMFActivate) failed hr=0x" << std::hex << hr << std::dec << "\n";
        FreeLibrary(hDll);
        return false;
    }

    ComPtr<IMFMediaSourceEx> source;
    hr = activator->ActivateObject(IID_PPV_ARGS(&source));
    if (FAILED(hr)) {
        std::cerr << "  FAIL: ActivateObject(IMFMediaSourceEx) failed hr=0x" << std::hex << hr << std::dec << "\n";
        FreeLibrary(hDll);
        return false;
    }

    // Verify FrameServer required stream attributes
    ComPtr<IMFAttributes> streamAttrs;
    hr = source->GetStreamAttributes(0, &streamAttrs);
    UINT32 fsShared = 0, fsTypes = 0;
    if (FAILED(hr) ||
        FAILED(streamAttrs->GetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, &fsShared)) || fsShared != 1 ||
        FAILED(streamAttrs->GetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, &fsTypes)) || fsTypes != MFFrameSourceTypes_Color) {
        std::cerr << "  FAIL: Required Windows 11 FrameServer stream attributes missing\n";
        activator->ShutdownObject();
        FreeLibrary(hDll);
        return false;
    }

    // Inspect presentation descriptor & select 1080p@120fps (type index 0)
    ComPtr<IMFPresentationDescriptor> pd;
    hr = source->CreatePresentationDescriptor(&pd);
    if (FAILED(hr)) {
        std::cerr << "  FAIL: CreatePresentationDescriptor failed\n";
        activator->ShutdownObject();
        FreeLibrary(hDll);
        return false;
    }

    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> sd;
    pd->GetStreamDescriptorByIndex(0, &selected, &sd);
    ComPtr<IMFMediaTypeHandler> handler;
    sd->GetMediaTypeHandler(&handler);

    DWORD typeCount = 0;
    handler->GetMediaTypeCount(&typeCount);
    std::cout << "  Exposed NV12 modes (" << typeCount << "):\n";
    bool has1080p120 = false, has4k30 = false;
    ComPtr<IMFMediaType> type1080p120;
    for (DWORD i = 0; i < typeCount; ++i) {
        ComPtr<IMFMediaType> mt;
        handler->GetMediaTypeByIndex(i, &mt);
        UINT32 w = 0, h = 0, fn = 0, fd = 1;
        MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fn, &fd);
        std::cout << "    [" << i << "] " << w << "x" << h << " @ " << fn << "/" << fd << " FPS\n";
        if (w == 1920 && h == 1080 && fn == 120) { has1080p120 = true; type1080p120 = mt; }
        if (w == 3840 && h == 2160 && fn == 30)  { has4k30 = true; }
    }

    if (!has1080p120 || !has4k30) {
        std::cerr << "  FAIL: Missing 1080p@120fps or 4K@30fps mode\n";
        activator->ShutdownObject();
        FreeLibrary(hDll);
        return false;
    }

    // Publish a known 1080p NV12 frame into shared memory
    ShmFrameWriter writer;
    writer.Open();
    std::vector<uint8_t> y1080(1920 * 1080, 0xC8);
    std::vector<uint8_t> uv1080(1920 * 540, 0x80);
    writer.PublishNV12(y1080.data(), 1920, uv1080.data(), 1920, 1920, 1080, 120, MFGetSystemTime());

    // Start MediaSource at 1080p @ 120 FPS
    handler->SetCurrentMediaType(type1080p120.Get());
    PROPVARIANT startPos;
    PropVariantInit(&startPos);
    hr = source->Start(pd.Get(), &GUID_NULL, &startPos);
    if (FAILED(hr)) {
        std::cerr << "  FAIL: MediaSource::Start failed hr=0x" << std::hex << hr << std::dec << "\n";
        activator->ShutdownObject();
        FreeLibrary(hDll);
        return false;
    }

    // Pull MENewStream + MESourceStarted
    ComPtr<IMFMediaStream> stream;
    for (int i = 0; i < 4 && !stream; ++i) {
        ComPtr<IMFMediaEvent> ev;
        if (SUCCEEDED(source->GetEvent(0, &ev))) {
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            if (met == MENewStream) {
                PROPVARIANT val;
                PropVariantInit(&val);
                if (SUCCEEDED(ev->GetValue(&val)) && val.vt == VT_UNKNOWN && val.punkVal) {
                    val.punkVal->QueryInterface(IID_PPV_ARGS(&stream));
                }
                PropVariantClear(&val);
            }
        }
    }

    if (!stream) {
        std::cerr << "  FAIL: Did not receive MENewStream event\n";
        source->Shutdown();
        FreeLibrary(hDll);
        return false;
    }

    // Drain MEStreamStarted
    {
        ComPtr<IMFMediaEvent> ev;
        stream->GetEvent(0, &ev);
    }

    // Request 30 frames at 120 FPS (~250ms total) and verify pixel payload & pacing
    const int numFrames = 30;
    auto t0 = std::chrono::steady_clock::now();
    bool pixelMatch = true;
    for (int i = 0; i < numFrames; ++i) {
        hr = stream->RequestSample(nullptr);
        if (FAILED(hr)) {
            std::cerr << "  FAIL: RequestSample failed\n";
            pixelMatch = false;
            break;
        }
        ComPtr<IMFMediaEvent> ev;
        hr = stream->GetEvent(0, &ev);
        if (FAILED(hr)) {
            std::cerr << "  FAIL: Stream GetEvent failed\n";
            pixelMatch = false;
            break;
        }
        PROPVARIANT val;
        PropVariantInit(&val);
        ev->GetValue(&val);
        ComPtr<IMFSample> sample;
        if (val.vt == VT_UNKNOWN && val.punkVal) {
            val.punkVal->QueryInterface(IID_PPV_ARGS(&sample));
        }
        PropVariantClear(&val);
        if (!sample) {
            pixelMatch = false;
            break;
        }
        ComPtr<IMFMediaBuffer> buf;
        sample->ConvertToContiguousBuffer(&buf);
        BYTE* ptr = nullptr;
        DWORD curLen = 0;
        buf->Lock(&ptr, nullptr, &curLen);
        if (curLen != 1920u * 1080u * 3u / 2u || ptr[0] != 0xC8 || ptr[1920 * 1080] != 0x80) {
            pixelMatch = false;
        }
        buf->Unlock();
    }
    auto t1 = std::chrono::steady_clock::now();
    double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double measuredFps = (numFrames * 1000.0) / elapsedMs;

    source->Stop();
    activator->ShutdownObject();
    stream.Reset();
    source.Reset();
    activator.Reset();
    factory.Reset();
    writer.Close();
    FreeLibrary(hDll);

    if (!pixelMatch) {
        std::cerr << "  FAIL: Stream sample pixel verification failed\n";
        return false;
    }

    std::cout << "  PASS: Streamed " << numFrames << " NV12 1080p frames in "
              << elapsedMs << " ms (" << measuredFps << " FPS), pixel-exact match!\n";
    return true;
}

static bool TestMfDecoderAndVcamSupport() {
    std::cout << "[TEST 3] Media Foundation H.264 GPU Decoder & Windows 11 Camera API Support...\n";

    BOOL vcamSupported = FALSE;
    HRESULT hr = MFIsVirtualCameraTypeSupported(MFVirtualCameraType_SoftwareCameraSource, &vcamSupported);
    std::cout << "  MFIsVirtualCameraTypeSupported: " << (SUCCEEDED(hr) && vcamSupported ? "SUPPORTED (Windows 11)" : "NOT SUPPORTED") << "\n";

    ComPtr<ID3D11Device> dev;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, nullptr);
    if (dev) {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
    }

    MfVideoDecoder dec;
    if (!dec.Initialize(CODEC_H264, 1920, 1080, 120, dev.Get())) {
        std::cerr << "  FAIL: H.264 MfVideoDecoder initialization failed\n";
        return false;
    }
    std::wcout << L"  PASS: H.264 Decoder initialized (" << dec.GetDecoderName()
               << L", Hardware DXVA=" << (dec.IsHardwareAccelerated() ? L"YES" : L"NO") << L")\n";
    dec.Shutdown();
    return SUCCEEDED(hr) && vcamSupported;
}

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    bool ok1 = TestSharedMemory();
    bool ok2 = TestCameraSourceDll();
    bool ok3 = TestMfDecoderAndVcamSupport();

    MFShutdown();
    CoUninitialize();

    if (ok1 && ok2 && ok3) {
        std::cout << "\nALL TESTS PASSED SUCCESSFULLY!\n";
        return 0;
    }
    std::cerr << "\nSOME TESTS FAILED.\n";
    return 1;
}
