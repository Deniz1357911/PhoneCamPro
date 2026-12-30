#include "phonecam_source.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace phonecam {

// Supported capture modes exposed to Windows Camera / Google Meet / Discord / Chrome / OBS / Zoom
// Includes Landscape (16:9), standard WebRTC (640x480 / 640x360), and Portrait (9:16) modes
static constexpr VideoFormatSpec kSupportedFormats[] = {
    { 1920, 1080, 120, 1 },
    { 1920, 1080,  60, 1 },
    { 1920, 1080,  30, 1 },
    { 3840, 2160,  30, 1 },
    { 1280,  720,  60, 1 },
    { 1280,  720,  30, 1 },
    {  640,  480,  30, 1 },
    {  640,  360,  30, 1 },
    { 1080, 1920, 120, 1 },
    { 1080, 1920,  60, 1 },
    { 1080, 1920,  30, 1 },
    { 2160, 3840,  30, 1 },
    {  720, 1280,  60, 1 },
    {  720, 1280,  30, 1 },
};

// ============================================================================
// PhoneCamMediaStream
// ============================================================================

PhoneCamMediaStream::PhoneCamMediaStream(PhoneCamMediaSource* parent, IMFStreamDescriptor* sd)
    : m_parent(parent), m_streamDesc(sd)
{
    g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
}

PhoneCamMediaStream::~PhoneCamMediaStream() {
    Shutdown();
    g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
}

HRESULT PhoneCamMediaStream::Initialize() {
    HRESULT hr = MFCreateEventQueue(&m_eventQueue);
    if (FAILED(hr)) return hr;
    m_shmScratch.resize(kMaxFrameBytes);
    return S_OK;
}

STDMETHODIMP PhoneCamMediaStream::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IMFMediaEventGenerator ||
        riid == IID_IMFMediaStream || riid == IID_IMFMediaStream2) {
        *ppv = static_cast<IMFMediaStream2*>(this);
    } else if (riid == __uuidof(IKsControl)) {
        *ppv = static_cast<IKsControl*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) PhoneCamMediaStream::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

STDMETHODIMP_(ULONG) PhoneCamMediaStream::Release() {
    ULONG c = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0) delete this;
    return c;
}

STDMETHODIMP PhoneCamMediaStream::GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) {
    ComPtr<IMFMediaEventQueue> eq;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isShutdown) return MF_E_SHUTDOWN;
        eq = m_eventQueue;
    }
    return eq->GetEvent(dwFlags, ppEvent);
}

STDMETHODIMP PhoneCamMediaStream::BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_eventQueue->BeginGetEvent(pCallback, punkState);
}

STDMETHODIMP PhoneCamMediaStream::EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_eventQueue->EndGetEvent(pResult, ppEvent);
}

STDMETHODIMP PhoneCamMediaStream::QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT* pvValue) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
}

STDMETHODIMP PhoneCamMediaStream::GetMediaSource(IMFMediaSource** ppMediaSource) {
    if (!ppMediaSource) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown || !m_parent) return MF_E_SHUTDOWN;
    return m_parent.CopyTo(ppMediaSource);
}

STDMETHODIMP PhoneCamMediaStream::GetStreamDescriptor(IMFStreamDescriptor** ppStreamDescriptor) {
    if (!ppStreamDescriptor) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_streamDesc.CopyTo(ppStreamDescriptor);
}

HRESULT PhoneCamMediaStream::Start(const PROPVARIANT* pvarStartPosition, IMFMediaType* activeType) {
    // Stop existing worker cleanly if restarting with a new format
    if (m_workerRunning.load(std::memory_order_acquire)) {
        m_workerRunning.store(false, std::memory_order_release);
        m_queueCv.notify_all();
        if (m_workerThread.joinable()) m_workerThread.join();
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;

    if (activeType) {
        UINT32 w = 1920, h = 1080, fn = 60, fd = 1;
        if (SUCCEEDED(MFGetAttributeSize(activeType, MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
            m_width = w;
            m_height = h;
        }
        if (SUCCEEDED(MFGetAttributeRatio(activeType, MF_MT_FRAME_RATE, &fn, &fd)) && fn > 0 && fd > 0) {
            m_fpsNum = fn;
            m_fpsDen = fd;
        }
    }

    m_state = MF_STREAM_STATE_RUNNING;

    PROPVARIANT emptyVar;
    PropVariantInit(&emptyVar);
    const PROPVARIANT* pos = pvarStartPosition ? pvarStartPosition : &emptyVar;
    HRESULT hr = m_eventQueue->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, pos);
    if (FAILED(hr)) return hr;

    m_workerRunning.store(true, std::memory_order_release);
    m_workerThread = std::thread(&PhoneCamMediaStream::WorkerLoop, this);
    return S_OK;
}

HRESULT PhoneCamMediaStream::Stop() {
    m_workerRunning.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> ql(m_queueMutex);
        m_tokenQueue.clear();
    }
    m_queueCv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    m_state = MF_STREAM_STATE_STOPPED;
    return m_eventQueue->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
}

HRESULT PhoneCamMediaStream::Shutdown() {
    m_workerRunning.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> ql(m_queueMutex);
        m_tokenQueue.clear();
    }
    m_queueCv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_isShutdown) {
        m_isShutdown = true;
        m_state = MF_STREAM_STATE_STOPPED;
        if (m_eventQueue) {
            m_eventQueue->Shutdown();
            m_eventQueue.Reset();
        }
        m_streamDesc.Reset();
        m_parent.Reset();
        m_shmReader.Close();
    }
    return S_OK;
}

STDMETHODIMP PhoneCamMediaStream::RequestSample(IUnknown* pToken) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isShutdown) return MF_E_SHUTDOWN;
        if (m_state != MF_STREAM_STATE_RUNNING) return MF_E_MEDIA_SOURCE_WRONGSTATE;
    }

    {
        std::lock_guard<std::mutex> ql(m_queueMutex);
        m_tokenQueue.emplace_back(pToken);
    }
    m_queueCv.notify_one();
    return S_OK;
}

STDMETHODIMP PhoneCamMediaStream::SetStreamState(MF_STREAM_STATE value) {
    if (value == MF_STREAM_STATE_RUNNING) {
        if (m_state == MF_STREAM_STATE_RUNNING) return S_OK;
        ComPtr<IMFMediaTypeHandler> handler;
        ComPtr<IMFMediaType> curType;
        if (m_streamDesc && SUCCEEDED(m_streamDesc->GetMediaTypeHandler(&handler))) {
            handler->GetCurrentMediaType(&curType);
        }
        return Start(nullptr, curType.Get());
    } else if (value == MF_STREAM_STATE_STOPPED) {
        if (m_state == MF_STREAM_STATE_STOPPED) return S_OK;
        return Stop();
    } else if (value == MF_STREAM_STATE_PAUSED) {
        return MF_E_INVALID_STATE_TRANSITION;
    }
    return E_INVALIDARG;
}

STDMETHODIMP PhoneCamMediaStream::GetStreamState(MF_STREAM_STATE* value) {
    if (!value) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mutex);
    *value = m_state;
    return S_OK;
}

STDMETHODIMP PhoneCamMediaStream::KsProperty(PKSPROPERTY Property, ULONG PropertyLength, LPVOID PropertyData, ULONG DataLength, ULONG* BytesReturned) {
    if (!Property || PropertyLength < sizeof(KSPROPERTY)) return E_INVALIDARG;
    if (BytesReturned) *BytesReturned = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP PhoneCamMediaStream::KsMethod(PKSMETHOD Method, ULONG MethodLength, LPVOID MethodData, ULONG DataLength, ULONG* BytesReturned) {
    if (!Method || MethodLength < sizeof(KSMETHOD)) return E_INVALIDARG;
    if (BytesReturned) *BytesReturned = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP PhoneCamMediaStream::KsEvent(PKSEVENT Event, ULONG EventLength, LPVOID EventData, ULONG DataLength, ULONG* BytesReturned) {
    if (BytesReturned) *BytesReturned = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

void PhoneCamMediaStream::WorkerLoop() {
    // High-resolution waitable timer enables accurate 8.33ms pacing for 120 FPS
    HANDLE hTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    const uint64_t frameInterval100ns =
        (10000000ULL * static_cast<uint64_t>(m_fpsDen)) / std::max<uint32_t>(1u, m_fpsNum);

    LONGLONG nextDeadline = MFGetSystemTime();

    while (m_workerRunning.load(std::memory_order_acquire)) {
        ComPtr<IUnknown> token;
        {
            std::unique_lock<std::mutex> ql(m_queueMutex);
            m_queueCv.wait(ql, [this]() {
                return !m_workerRunning.load(std::memory_order_acquire) || !m_tokenQueue.empty();
            });
            if (!m_workerRunning.load(std::memory_order_acquire)) break;
            token = std::move(m_tokenQueue.front());
            m_tokenQueue.pop_front();
        }

        // Pace frame delivery to requested FPS (e.g. 120fps = 8.333ms)
        LONGLONG now = MFGetSystemTime();
        if (now < nextDeadline) {
            LONGLONG wait100ns = nextDeadline - now;
            // Cap wait to 2 frame intervals to handle clock jumps cleanly
            if (wait100ns > static_cast<LONGLONG>(frameInterval100ns * 2)) {
                wait100ns = static_cast<LONGLONG>(frameInterval100ns);
                nextDeadline = now + wait100ns;
            }
            if (hTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait100ns; // relative 100ns units
                if (SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(hTimer, 100);
                }
            } else {
                DWORD ms = static_cast<DWORD>(wait100ns / 10000);
                if (ms > 0) Sleep(ms);
            }
        }
        now = MFGetSystemTime();
        nextDeadline = std::max(now, nextDeadline + static_cast<LONGLONG>(frameInterval100ns));

        if (!m_workerRunning.load(std::memory_order_acquire)) break;

        ComPtr<IMFSample> sample;
        if (SUCCEEDED(CreateFrameSample(&sample)) && sample) {
            if (token) {
                sample->SetUnknown(MFSampleExtension_Token, token.Get());
            }
            sample->SetSampleTime(now);
            sample->SetSampleDuration(static_cast<LONGLONG>(frameInterval100ns));
            sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);

            ComPtr<IMFMediaEventQueue> eq;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_isShutdown && m_state == MF_STREAM_STATE_RUNNING) {
                    eq = m_eventQueue;
                }
            }
            if (eq) {
                eq->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
            }
        }
    }

    if (hTimer) {
        CloseHandle(hTimer);
    }
}

HRESULT PhoneCamMediaStream::CreateFrameSample(IMFSample** ppSample) {
    if (!ppSample) return E_POINTER;
    *ppSample = nullptr;

    const uint32_t dstW = m_width;
    const uint32_t dstH = m_height;
    const uint32_t dstBytes = dstW * dstH * 3 / 2;

    ComPtr<IMFSample> sample;
    HRESULT hr = MFCreateSample(&sample);
    if (FAILED(hr)) return hr;

    ComPtr<IMFMediaBuffer> buffer;
    hr = MFCreate2DMediaBuffer(dstW, dstH, MFVideoFormat_NV12.Data1, FALSE, &buffer);
    if (FAILED(hr)) {
        hr = MFCreateMemoryBuffer(dstBytes, &buffer);
        if (FAILED(hr)) return hr;
    }

    BYTE* dstPtr = nullptr;
    DWORD maxLen = 0;
    hr = buffer->Lock(&dstPtr, &maxLen, nullptr);
    if (FAILED(hr)) return hr;

    if (maxLen >= dstBytes) {
        auto readRes = m_shmReader.ReadLatestNV12(m_shmScratch.data(), static_cast<uint32_t>(m_shmScratch.size()));
        if (readRes.valid) {
            if (readRes.width == dstW && readRes.height == dstH) {
                std::memcpy(dstPtr, m_shmScratch.data(), dstBytes);
            } else {
                ScaleNV12(m_shmScratch.data(), readRes.width, readRes.height, dstPtr, dstW, dstH);
            }
        } else {
            FillStandbyNV12(dstPtr, dstW, dstH, m_standbyFrameCounter++);
        }
    }

    buffer->Unlock();
    buffer->SetCurrentLength(dstBytes);

    hr = sample->AddBuffer(buffer.Get());
    if (FAILED(hr)) return hr;

    *ppSample = sample.Detach();
    return S_OK;
}

void PhoneCamMediaStream::ScaleNV12(
    const uint8_t* src, uint32_t srcW, uint32_t srcH,
    uint8_t* dst, uint32_t dstW, uint32_t dstH)
{
    // Aspect-ratio preserving NV12 scaler (letterbox / pillarbox with clean black bars so
    // vertical 9:16 video is NEVER stretched in landscape 16:9 apps like Discord/Zoom)
    const uint64_t lhs = static_cast<uint64_t>(srcW) * dstH;
    const uint64_t rhs = static_cast<uint64_t>(dstW) * srcH;

    uint32_t fitW = dstW;
    uint32_t fitH = dstH;
    if (lhs > rhs) {
        // Source is wider -> letterbox top/bottom
        fitW = dstW;
        fitH = static_cast<uint32_t>((static_cast<uint64_t>(dstW) * srcH) / srcW);
    } else if (lhs < rhs) {
        // Source is taller (e.g. portrait 1080x1920 in landscape 1920x1080) -> pillarbox left/right
        fitH = dstH;
        fitW = static_cast<uint32_t>((static_cast<uint64_t>(dstH) * srcW) / srcH);
    }
    // Keep even dimensions for NV12 4:2:0 alignment
    fitW = std::max(2u, fitW & ~1u);
    fitH = std::max(2u, fitH & ~1u);
    const uint32_t offX = ((dstW - fitW) / 2u) & ~1u;
    const uint32_t offY = ((dstH - fitH) / 2u) & ~1u;

    // Clear background to NV12 black (Y=16, UV=128) only when letterboxing/pillarboxing
    if (fitW != dstW || fitH != dstH) {
        std::memset(dst, 16, static_cast<size_t>(dstW) * dstH);
        std::memset(dst + static_cast<size_t>(dstW) * dstH, 128, static_cast<size_t>(dstW) * (dstH / 2));
    }

    const uint32_t stepX = (srcW << 16) / fitW;
    const uint32_t stepY = (srcH << 16) / fitH;

    // Y plane
    for (uint32_t y = 0; y < fitH; ++y) {
        const uint32_t sy = (y * stepY) >> 16;
        const uint8_t* sRow = src + static_cast<size_t>(sy) * srcW;
        uint8_t* dRow = dst + static_cast<size_t>(offY + y) * dstW + offX;
        uint32_t sxFixed = 0;
        for (uint32_t x = 0; x < fitW; ++x) {
            dRow[x] = sRow[sxFixed >> 16];
            sxFixed += stepX;
        }
    }

    // UV plane (interleaved U,V pairs: width/2 pairs per row, height/2 rows)
    const uint8_t* srcUv = src + static_cast<size_t>(srcW) * srcH;
    uint8_t* dstUv       = dst + static_cast<size_t>(dstW) * dstH;
    const uint32_t srcUvW = srcW / 2;
    const uint32_t srcUvH = srcH / 2;
    const uint32_t fitUvW = fitW / 2;
    const uint32_t fitUvH = fitH / 2;
    const uint32_t offUvX = offX / 2;
    const uint32_t offUvY = offY / 2;

    const uint32_t uvStepX = (srcUvW << 16) / fitUvW;
    const uint32_t uvStepY = (srcUvH << 16) / fitUvH;

    for (uint32_t y = 0; y < fitUvH; ++y) {
        const uint32_t sy = (y * uvStepY) >> 16;
        const uint16_t* sRow = reinterpret_cast<const uint16_t*>(srcUv + static_cast<size_t>(sy) * srcW);
        uint16_t* dRow       = reinterpret_cast<uint16_t*>(dstUv + static_cast<size_t>(offUvY + y) * dstW) + offUvX;
        uint32_t sxFixed = 0;
        for (uint32_t x = 0; x < fitUvW; ++x) {
            dRow[x] = sRow[sxFixed >> 16];
            sxFixed += uvStepX;
        }
    }
}

void PhoneCamMediaStream::FillStandbyNV12(uint8_t* dst, uint32_t w, uint32_t h, uint64_t frameIdx) {
    // Sleek dark slate background with an animated cyan progress bar so apps immediately get valid frames
    uint8_t* yPlane  = dst;
    uint8_t* uvPlane = dst + static_cast<size_t>(w) * h;

    // Dark slate background (Y ~ 24, U ~ 134, V ~ 122)
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t shade = static_cast<uint8_t>(20 + (y * 16) / h);
        std::memset(yPlane + static_cast<size_t>(y) * w, shade, w);
    }

    const uint32_t uvRows = h / 2;
    for (uint32_t r = 0; r < uvRows; ++r) {
        uint8_t* row = uvPlane + static_cast<size_t>(r) * w;
        for (uint32_t x = 0; x < w; x += 2) {
            row[x]     = 134; // U
            row[x + 1] = 122; // V
        }
    }

    // Draw subtle center standby indicator bar
    const uint32_t barW = w / 3;
    const uint32_t barH = std::max(8u, h / 90);
    const uint32_t barX0 = (w - barW) / 2;
    const uint32_t barY0 = (h - barH) / 2;

    const uint32_t pulseW = barW / 4;
    const uint32_t phase = static_cast<uint32_t>((frameIdx * 6) % (barW - pulseW));

    for (uint32_t y = barY0; y < barY0 + barH && y < h; ++y) {
        uint8_t* yRow = yPlane + static_cast<size_t>(y) * w;
        std::memset(yRow + barX0, 52, barW);
        std::memset(yRow + barX0 + phase, 190, pulseW);
    }
    for (uint32_t y = barY0 / 2; y < (barY0 + barH) / 2 && y < uvRows; ++y) {
        uint8_t* uvRow = uvPlane + static_cast<size_t>(y) * w;
        for (uint32_t x = (barX0 + phase) & ~1u; x < barX0 + phase + pulseW && x + 1 < w; x += 2) {
            uvRow[x]     = 168; // Cyan-ish U
            uvRow[x + 1] = 90;  // Cyan-ish V
        }
    }
}

// ============================================================================
// PhoneCamMediaSource
// ============================================================================

PhoneCamMediaSource::PhoneCamMediaSource() {
    g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
}

PhoneCamMediaSource::~PhoneCamMediaSource() {
    Shutdown();
    g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
}

HRESULT PhoneCamMediaSource::CreateNV12MediaType(const VideoFormatSpec& spec, IMFMediaType** ppType) {
    if (!ppType) return E_POINTER;
    *ppType = nullptr;

    ComPtr<IMFMediaType> mt;
    HRESULT hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;

    const uint32_t sampleSize = spec.width * spec.height * 3 / 2;
    const uint64_t avgBitrate64 =
        static_cast<uint64_t>(spec.width) * spec.height * 12ULL * spec.fpsNum / spec.fpsDen;
    const uint32_t avgBitrate =
        static_cast<uint32_t>(std::min<uint64_t>(avgBitrate64, UINT32_MAX));

    hr = mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, spec.width, spec.height);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, spec.fpsNum, spec.fpsDen);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MIN, spec.fpsNum, spec.fpsDen);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MAX, spec.fpsNum, spec.fpsDen);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_DEFAULT_STRIDE, spec.width);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_SAMPLE_SIZE, sampleSize);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_AVG_BITRATE, avgBitrate);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    if (SUCCEEDED(hr)) hr = mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);

    if (FAILED(hr)) return hr;
    *ppType = mt.Detach();
    return S_OK;
}

HRESULT PhoneCamMediaSource::Initialize(IMFAttributes* initAttributes) {
    HRESULT hr = MFCreateEventQueue(&m_eventQueue);
    if (FAILED(hr)) return hr;

    // Source attributes required by Windows 11 FrameServer
    hr = MFCreateAttributes(&m_sourceAttrs, 8);
    if (FAILED(hr)) return hr;
    if (initAttributes) {
        initAttributes->CopyAllItems(m_sourceAttrs.Get());
    }
    m_sourceAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    m_sourceAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_CATEGORY, KSCATEGORY_VIDEO_CAMERA);

    // Stream attributes required by Windows 11 FrameServer
    hr = MFCreateAttributes(&m_streamAttrs, 8);
    if (FAILED(hr)) return hr;
    m_streamAttrs->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
    m_streamAttrs->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
    m_streamAttrs->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
    m_streamAttrs->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);

    // Build media types list
    constexpr DWORD kNumFormats = static_cast<DWORD>(sizeof(kSupportedFormats) / sizeof(kSupportedFormats[0]));
    std::vector<ComPtr<IMFMediaType>> types(kNumFormats);
    std::vector<IMFMediaType*> rawTypes(kNumFormats);
    for (DWORD i = 0; i < kNumFormats; ++i) {
        hr = CreateNV12MediaType(kSupportedFormats[i], &types[i]);
        if (FAILED(hr)) return hr;
        rawTypes[i] = types[i].Get();
    }

    ComPtr<IMFStreamDescriptor> sd;
    hr = MFCreateStreamDescriptor(0, kNumFormats, rawTypes.data(), &sd);
    if (FAILED(hr)) return hr;

    // Copy stream attributes onto the StreamDescriptor as well (FrameServer inspects both)
    m_streamAttrs->CopyAllItems(sd.Get());

    ComPtr<IMFMediaTypeHandler> handler;
    hr = sd->GetMediaTypeHandler(&handler);
    if (FAILED(hr)) return hr;
    // Default media type: 1080p@60fps (index 1) or 1080p@120fps (index 0)
    hr = handler->SetCurrentMediaType(rawTypes[1]);
    if (FAILED(hr)) return hr;

    IMFStreamDescriptor* sdArray[1] = { sd.Get() };
    hr = MFCreatePresentationDescriptor(1, sdArray, &m_presDesc);
    if (FAILED(hr)) return hr;
    hr = m_presDesc->SelectStream(0);
    if (FAILED(hr)) return hr;

    m_stream.Attach(new (std::nothrow) PhoneCamMediaStream(this, sd.Get()));
    if (!m_stream) return E_OUTOFMEMORY;
    return m_stream->Initialize();
}

STDMETHODIMP PhoneCamMediaSource::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IMFMediaEventGenerator ||
        riid == IID_IMFMediaSource || riid == IID_IMFMediaSourceEx) {
        *ppv = static_cast<IMFMediaSourceEx*>(this);
    } else if (riid == IID_IMFGetService) {
        *ppv = static_cast<IMFGetService*>(this);
    } else if (riid == __uuidof(IKsControl)) {
        *ppv = static_cast<IKsControl*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) PhoneCamMediaSource::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

STDMETHODIMP_(ULONG) PhoneCamMediaSource::Release() {
    ULONG c = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0) delete this;
    return c;
}

STDMETHODIMP PhoneCamMediaSource::GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) {
    ComPtr<IMFMediaEventQueue> eq;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isShutdown) return MF_E_SHUTDOWN;
        eq = m_eventQueue;
    }
    return eq->GetEvent(dwFlags, ppEvent);
}

STDMETHODIMP PhoneCamMediaSource::BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_eventQueue->BeginGetEvent(pCallback, punkState);
}

STDMETHODIMP PhoneCamMediaSource::EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_eventQueue->EndGetEvent(pResult, ppEvent);
}

STDMETHODIMP PhoneCamMediaSource::QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT* pvValue) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
}

STDMETHODIMP PhoneCamMediaSource::GetCharacteristics(DWORD* pdwCharacteristics) {
    if (!pdwCharacteristics) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    *pdwCharacteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
}

STDMETHODIMP PhoneCamMediaSource::CreatePresentationDescriptor(IMFPresentationDescriptor** ppPresentationDescriptor) {
    if (!ppPresentationDescriptor) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_presDesc->Clone(ppPresentationDescriptor);
}

STDMETHODIMP PhoneCamMediaSource::Start(
    IMFPresentationDescriptor* pPresentationDescriptor,
    const GUID* pguidTimeFormat,
    const PROPVARIANT* pvarStartPosition)
{
    if (!pPresentationDescriptor || !pvarStartPosition) return E_INVALIDARG;
    if (pguidTimeFormat && *pguidTimeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;

    ComPtr<PhoneCamMediaStream> stream;
    ComPtr<IMFMediaEventQueue> eq;
    ComPtr<IMFMediaType> selectedType;
    BOOL streamSelected = FALSE;
    bool firstStart = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isShutdown) return MF_E_SHUTDOWN;

        DWORD streamCount = 0;
        HRESULT hr = pPresentationDescriptor->GetStreamDescriptorCount(&streamCount);
        if (FAILED(hr) || streamCount == 0) return E_INVALIDARG;

        ComPtr<IMFStreamDescriptor> sd;
        hr = pPresentationDescriptor->GetStreamDescriptorByIndex(0, &streamSelected, &sd);
        if (FAILED(hr)) return hr;

        if (sd) {
            ComPtr<IMFMediaTypeHandler> handler;
            if (SUCCEEDED(sd->GetMediaTypeHandler(&handler))) {
                handler->GetCurrentMediaType(&selectedType);
            }
            // Also mirror selected media type onto our internal stream descriptor
            if (selectedType && m_presDesc) {
                BOOL dummy = FALSE;
                ComPtr<IMFStreamDescriptor> mySd;
                if (SUCCEEDED(m_presDesc->GetStreamDescriptorByIndex(0, &dummy, &mySd))) {
                    ComPtr<IMFMediaTypeHandler> myHandler;
                    if (SUCCEEDED(mySd->GetMediaTypeHandler(&myHandler))) {
                        myHandler->SetCurrentMediaType(selectedType.Get());
                    }
                }
            }
        }

        stream = m_stream;
        eq = m_eventQueue;
        firstStart = !m_hasStartedOnce;
        m_hasStartedOnce = true;
    }

    if (streamSelected && stream) {
        MediaEventType streamEvent = firstStart ? MENewStream : MEUpdatedStream;
        HRESULT hr = eq->QueueEventParamUnk(streamEvent, GUID_NULL, S_OK, static_cast<IMFMediaStream*>(stream.Get()));
        if (FAILED(hr)) return hr;

        hr = stream->Start(pvarStartPosition, selectedType.Get());
        if (FAILED(hr)) return hr;
    }

    return eq->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, pvarStartPosition);
}

STDMETHODIMP PhoneCamMediaSource::Stop() {
    ComPtr<PhoneCamMediaStream> stream;
    ComPtr<IMFMediaEventQueue> eq;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isShutdown) return MF_E_SHUTDOWN;
        stream = m_stream;
        eq = m_eventQueue;
    }
    if (stream) {
        stream->Stop();
    }
    return eq->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
}

STDMETHODIMP PhoneCamMediaSource::Pause() {
    return MF_E_INVALID_STATE_TRANSITION;
}

STDMETHODIMP PhoneCamMediaSource::Shutdown() {
    ComPtr<PhoneCamMediaStream> stream;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isShutdown) return S_OK;
        m_isShutdown = true;
        stream = std::move(m_stream);
        if (m_eventQueue) {
            m_eventQueue->Shutdown();
            m_eventQueue.Reset();
        }
        m_presDesc.Reset();
        m_sourceAttrs.Reset();
        m_streamAttrs.Reset();
        m_d3dManager.Reset();
    }
    if (stream) {
        stream->Shutdown();
    }
    return S_OK;
}

STDMETHODIMP PhoneCamMediaSource::GetSourceAttributes(IMFAttributes** ppAttributes) {
    if (!ppAttributes) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_sourceAttrs.CopyTo(ppAttributes);
}

STDMETHODIMP PhoneCamMediaSource::GetStreamAttributes(DWORD dwStreamIdentifier, IMFAttributes** ppAttributes) {
    if (!ppAttributes) return E_POINTER;
    if (dwStreamIdentifier != 0) return MF_E_INVALIDSTREAMNUMBER;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    return m_streamAttrs.CopyTo(ppAttributes);
}

STDMETHODIMP PhoneCamMediaSource::SetD3DManager(IUnknown* pManager) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isShutdown) return MF_E_SHUTDOWN;
    m_d3dManager = pManager;
    return S_OK;
}

STDMETHODIMP PhoneCamMediaSource::GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject) {
    if (!ppvObject) return E_POINTER;
    *ppvObject = nullptr;
    if (guidService == MF_MEDIASOURCE_SERVICE || riid == __uuidof(IKsControl)) {
        return QueryInterface(riid, ppvObject);
    }
    return MF_E_UNSUPPORTED_SERVICE;
}

STDMETHODIMP PhoneCamMediaSource::KsProperty(PKSPROPERTY Property, ULONG PropertyLength, LPVOID PropertyData, ULONG DataLength, ULONG* BytesReturned) {
    if (!Property || PropertyLength < sizeof(KSPROPERTY)) return E_INVALIDARG;
    if (BytesReturned) *BytesReturned = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP PhoneCamMediaSource::KsMethod(PKSMETHOD Method, ULONG MethodLength, LPVOID MethodData, ULONG DataLength, ULONG* BytesReturned) {
    if (!Method || MethodLength < sizeof(KSMETHOD)) return E_INVALIDARG;
    if (BytesReturned) *BytesReturned = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP PhoneCamMediaSource::KsEvent(PKSEVENT Event, ULONG EventLength, LPVOID EventData, ULONG DataLength, ULONG* BytesReturned) {
    if (BytesReturned) *BytesReturned = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

// ============================================================================
// PhoneCamActivator (IMFActivate)
// ============================================================================

PhoneCamActivator::PhoneCamActivator() {
    g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
}

PhoneCamActivator::~PhoneCamActivator() {
    g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
}

HRESULT PhoneCamActivator::Initialize() {
    return MFCreateAttributes(&m_attrs, 8);
}

STDMETHODIMP PhoneCamActivator::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IMFAttributes || riid == IID_IMFActivate) {
        *ppv = static_cast<IMFActivate*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) PhoneCamActivator::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

STDMETHODIMP_(ULONG) PhoneCamActivator::Release() {
    ULONG c = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0) delete this;
    return c;
}

STDMETHODIMP PhoneCamActivator::ActivateObject(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_source) {
        ComPtr<PhoneCamMediaSource> src;
        src.Attach(new (std::nothrow) PhoneCamMediaSource());
        if (!src) return E_OUTOFMEMORY;
        HRESULT hr = src->Initialize(m_attrs.Get());
        if (FAILED(hr)) return hr;
        m_source = std::move(src);
    }
    return m_source->QueryInterface(riid, ppv);
}

STDMETHODIMP PhoneCamActivator::ShutdownObject() {
    ComPtr<PhoneCamMediaSource> src;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        src = std::move(m_source);
    }
    if (src) {
        return src->Shutdown();
    }
    return S_OK;
}

STDMETHODIMP PhoneCamActivator::DetachObject() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_source.Reset();
    return S_OK;
}

} // namespace phonecam
