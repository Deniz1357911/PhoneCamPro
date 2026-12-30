#include "mf_decoder.h"
#include <wmcodecdsp.h>
#include <algorithm>
#include <cstring>

namespace phonecam {

bool MfVideoDecoder::Initialize(CodecType codec, uint32_t width, uint32_t height, uint32_t fps, ID3D11Device* d3dDevice) {
    Shutdown();

    m_codec         = codec;
    m_codedWidth    = width;
    m_codedHeight   = height;
    m_visibleWidth  = width;
    m_visibleHeight = height;
    m_defaultStride = width;
    m_fps           = std::max(1u, fps);

    HRESULT hr = S_OK;

    if (codec == CODEC_H264) {
        // Windows inbox H.264 decoder: synchronous, ultra-reliable, supports DXVA/D3D11 GPU decode + LowLatencyMode!
        hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_decoder));
        m_decoderName = L"Microsoft H.264 Video Decoder MFT";
        m_isAsync = false;
    } else {
        // Enumerate HEVC decoders (prefer sync/hardware)
        MFT_REGISTER_TYPE_INFO inInfo  = { MFMediaType_Video, MFVideoFormat_HEVC };
        MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, MFVideoFormat_NV12 };
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_DECODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
            &inInfo, &outInfo, &activates, &count);

        if (SUCCEEDED(hr) && count > 0) {
            // Try sync decoders first, then async
            for (int pass = 0; pass < 2 && !m_decoder; ++pass) {
                for (UINT32 i = 0; i < count; ++i) {
                    UINT32 isAsyncFlag = 0;
                    activates[i]->GetUINT32(MF_TRANSFORM_ASYNC, &isAsyncFlag);
                    if ((pass == 0 && isAsyncFlag != 0) || (pass == 1 && isAsyncFlag == 0)) continue;

                    ComPtr<IMFTransform> mft;
                    if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&mft)))) {
                        WCHAR* name = nullptr;
                        UINT32 nameLen = 0;
                        if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &nameLen))) {
                            m_decoderName = name;
                            CoTaskMemFree(name);
                        } else {
                            m_decoderName = L"HEVC Video Decoder MFT";
                        }
                        m_decoder = mft;
                        m_isAsync = (isAsyncFlag != 0);
                        break;
                    }
                }
            }
            for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
            CoTaskMemFree(activates);
        }
    }

    if (!m_decoder) {
        return false;
    }

    // Unlock async MFT if needed
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(m_decoder->GetAttributes(&attrs)) && attrs) {
        UINT32 asyncVal = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncVal)) && asyncVal != 0) {
            m_isAsync = true;
            attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            m_decoder.As(&m_asyncGen);
        }

        // Enable low-latency mode (0-frame buffering for IPPP streams)
        attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);

        // Wire D3D11 GPU hardware decoding if caller provided a D3D11 device
        UINT32 d3d11Aware = 0;
        if (d3dDevice && SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware)) && d3d11Aware != 0) {
            UINT resetToken = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, &m_dxgiManager))) {
                if (SUCCEEDED(m_dxgiManager->ResetDevice(d3dDevice, resetToken))) {
                    if (SUCCEEDED(m_decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                        reinterpret_cast<ULONG_PTR>(m_dxgiManager.Get())))) {
                        m_d3dDevice = d3dDevice;
                        d3dDevice->GetImmediateContext(&m_d3dContext);
                        m_usingD3D11 = true;
                    }
                }
            }
        }
    }

    // Also set low latency via ICodecAPI if supported
    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(m_decoder.As(&codecApi))) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = VARIANT_TRUE;
        codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }

    if (!ConfigureTypes(codec, width, height, m_fps)) {
        Shutdown();
        return false;
    }

    hr = m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }
    m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    m_initialized = true;
    return true;
}

void MfVideoDecoder::Shutdown() {
    if (m_decoder) {
        m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        if (m_usingD3D11) {
            m_decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
        }
    }
    m_stagingTex.Reset();
    m_d3dContext.Reset();
    m_d3dDevice.Reset();
    m_dxgiManager.Reset();
    m_asyncGen.Reset();
    m_decoder.Reset();
    m_initialized = false;
    m_usingD3D11 = false;
    m_isAsync = false;
    m_providesSamples = false;
}

void MfVideoDecoder::Flush() {
    if (m_decoder) {
        m_decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
}

bool MfVideoDecoder::ConfigureTypes(CodecType codec, uint32_t width, uint32_t height, uint32_t fps) {
    ComPtr<IMFMediaType> inType;
    if (FAILED(MFCreateMediaType(&inType))) return false;

    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, codec == CODEC_HEVC ? MFVideoFormat_HEVC : MFVideoFormat_H264);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps, 1);

    HRESULT hr = m_decoder->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) return false;

    return SelectNV12OutputType();
}

bool MfVideoDecoder::SelectNV12OutputType() {
    for (DWORD i = 0; ; ++i) {
        ComPtr<IMFMediaType> outType;
        HRESULT hr = m_decoder->GetOutputAvailableType(0, i, &outType);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) break;

        GUID subtype = GUID_NULL;
        if (SUCCEEDED(outType->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
            if (SUCCEEDED(m_decoder->SetOutputType(0, outType.Get(), 0))) {
                UpdateOutputGeometry(outType.Get());

                MFT_OUTPUT_STREAM_INFO info{};
                if (SUCCEEDED(m_decoder->GetOutputStreamInfo(0, &info))) {
                    m_providesSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                }
                return true;
            }
        }
    }
    return false;
}

void MfVideoDecoder::UpdateOutputGeometry(IMFMediaType* outType) {
    if (!outType) return;

    UINT32 cw = m_codedWidth, ch = m_codedHeight;
    if (SUCCEEDED(MFGetAttributeSize(outType, MF_MT_FRAME_SIZE, &cw, &ch)) && cw > 0 && ch > 0) {
        m_codedWidth  = cw;
        m_codedHeight = ch;
    }

    m_visibleWidth  = m_codedWidth;
    m_visibleHeight = m_codedHeight;

    MFVideoArea area{};
    UINT32 areaSize = 0;
    if (SUCCEEDED(outType->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
        areaSize == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
        m_visibleWidth  = static_cast<uint32_t>(area.Area.cx);
        m_visibleHeight = static_cast<uint32_t>(area.Area.cy);
    }

    UINT32 stride = m_codedWidth;
    if (SUCCEEDED(outType->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && stride > 0) {
        m_defaultStride = stride;
    } else {
        m_defaultStride = m_codedWidth;
    }
}

bool MfVideoDecoder::DecodeFrame(
    const uint8_t* annexBData,
    uint32_t dataSize,
    int64_t timestamp100ns,
    bool isKeyframe,
    const std::function<void(const DecodedNV12Frame&)>& onDecoded)
{
    if (!m_initialized || !m_decoder || !annexBData || dataSize == 0) return false;

    ComPtr<IMFSample> inSample;
    if (FAILED(MFCreateSample(&inSample))) return false;

    ComPtr<IMFMediaBuffer> inBuf;
    if (FAILED(MFCreateMemoryBuffer(dataSize, &inBuf))) return false;

    BYTE* ptr = nullptr;
    if (FAILED(inBuf->Lock(&ptr, nullptr, nullptr))) return false;
    std::memcpy(ptr, annexBData, dataSize);
    inBuf->Unlock();
    inBuf->SetCurrentLength(dataSize);

    inSample->AddBuffer(inBuf.Get());
    inSample->SetSampleTime(timestamp100ns);
    inSample->SetSampleDuration(10000000LL / std::max(1u, m_fps));
    if (isKeyframe) {
        inSample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    }

    if (m_isAsync && m_asyncGen) {
        // Async MFT event pump
        bool inputFed = false;
        for (int spin = 0; spin < 16; ++spin) {
            ComPtr<IMFMediaEvent> ev;
            HRESULT hr = m_asyncGen->GetEvent(inputFed ? MF_EVENT_FLAG_NO_WAIT : 0, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) break;
            if (FAILED(hr)) break;

            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            if (met == METransformNeedInput && !inputFed) {
                if (SUCCEEDED(m_decoder->ProcessInput(0, inSample.Get(), 0))) {
                    inputFed = true;
                }
            } else if (met == METransformHaveOutput) {
                DrainOutputs(onDecoded);
            }
        }
        return inputFed;
    }

    // Synchronous MFT path (default for H.264 inbox + D3D11 DXVA)
    HRESULT hr = m_decoder->ProcessInput(0, inSample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        DrainOutputs(onDecoded);
        hr = m_decoder->ProcessInput(0, inSample.Get(), 0);
    }
    if (FAILED(hr)) return false;

    DrainOutputs(onDecoded);
    return true;
}

bool MfVideoDecoder::DrainOutputs(const std::function<void(const DecodedNV12Frame&)>& onDecoded) {
    bool gotAny = false;

    for (int iter = 0; iter < 16; ++iter) {
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        outBuf.dwStreamID = 0;

        ComPtr<IMFSample> allocSample;
        if (!m_providesSamples) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (SUCCEEDED(m_decoder->GetOutputStreamInfo(0, &info)) && info.cbSize > 0) {
                if (SUCCEEDED(MFCreateSample(&allocSample))) {
                    ComPtr<IMFMediaBuffer> mb;
                    if (SUCCEEDED(MFCreateMemoryBuffer(info.cbSize, &mb))) {
                        allocSample->AddBuffer(mb.Get());
                        outBuf.pSample = allocSample.Get();
                    }
                }
            }
        }

        DWORD status = 0;
        HRESULT hr = m_decoder->ProcessOutput(0, 1, &outBuf, &status);

        if (outBuf.pEvents) {
            outBuf.pEvents->Release();
            outBuf.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (outBuf.pSample && m_providesSamples) outBuf.pSample->Release();
            if (!SelectNV12OutputType()) break;
            continue;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (outBuf.pSample && m_providesSamples) outBuf.pSample->Release();
            break;
        }

        if (SUCCEEDED(hr) && outBuf.pSample) {
            ExtractSampleToCallback(outBuf.pSample, onDecoded);
            gotAny = true;
            if (m_providesSamples) {
                outBuf.pSample->Release();
            }
        } else {
            if (outBuf.pSample && m_providesSamples) outBuf.pSample->Release();
            break;
        }
    }
    return gotAny;
}

bool MfVideoDecoder::EnsureStagingTexture(uint32_t texW, uint32_t texH, DXGI_FORMAT fmt) {
    if (m_stagingTex && m_stagingW == texW && m_stagingH == texH && m_stagingFmt == fmt) {
        return true;
    }
    m_stagingTex.Reset();
    if (!m_d3dDevice) return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = texW;
    desc.Height = texH;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    if (FAILED(m_d3dDevice->CreateTexture2D(&desc, nullptr, &m_stagingTex))) {
        return false;
    }
    m_stagingW = texW;
    m_stagingH = texH;
    m_stagingFmt = fmt;
    return true;
}

bool MfVideoDecoder::ExtractSampleToCallback(
    IMFSample* sample,
    const std::function<void(const DecodedNV12Frame&)>& onDecoded)
{
    if (!sample || !onDecoded) return false;

    LONGLONG pts = 0;
    sample->GetSampleTime(&pts);

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) {
        if (FAILED(sample->GetBufferByIndex(0, &buf)) || !buf) return false;
    }

    // Path 1: GPU D3D11 DXVA decoded texture (IMFDXGIBuffer)
    ComPtr<IMFDXGIBuffer> dxgiBuf;
    if (m_usingD3D11 && m_d3dContext && SUCCEEDED(buf.As(&dxgiBuf))) {
        ComPtr<ID3D11Texture2D> gpuTex;
        UINT subresource = 0;
        if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&gpuTex))) &&
            SUCCEEDED(dxgiBuf->GetSubresourceIndex(&subresource)))
        {
            D3D11_TEXTURE2D_DESC td{};
            gpuTex->GetDesc(&td);

            if (EnsureStagingTexture(td.Width, td.Height, td.Format)) {
                m_d3dContext->CopySubresourceRegion(m_stagingTex.Get(), 0, 0, 0, 0, gpuTex.Get(), subresource, nullptr);

                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(m_d3dContext->Map(m_stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                    const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
                    DecodedNV12Frame frame{};
                    frame.yPlane   = base;
                    frame.yStride  = mapped.RowPitch;
                    frame.uvPlane  = base + static_cast<size_t>(mapped.RowPitch) * td.Height;
                    frame.uvStride = mapped.RowPitch;
                    frame.width    = std::min(m_visibleWidth, td.Width);
                    frame.height   = std::min(m_visibleHeight, td.Height);
                    frame.timestamp100ns = pts;

                    onDecoded(frame);
                    m_d3dContext->Unmap(m_stagingTex.Get(), 0);
                    return true;
                }
            }
        }
    }

    // Path 2: IMF2DBuffer (system memory with explicit pitch)
    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buf.As(&buf2d))) {
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch)) && scan0 && pitch > 0) {
            DecodedNV12Frame frame{};
            frame.yPlane   = scan0;
            frame.yStride  = static_cast<uint32_t>(pitch);
            frame.uvPlane  = scan0 + static_cast<size_t>(pitch) * m_codedHeight;
            frame.uvStride = static_cast<uint32_t>(pitch);
            frame.width    = m_visibleWidth;
            frame.height   = m_visibleHeight;
            frame.timestamp100ns = pts;

            onDecoded(frame);
            buf2d->Unlock2D();
            return true;
        }
    }

    // Path 3: Plain contiguous IMFMediaBuffer
    BYTE* data = nullptr;
    DWORD curLen = 0;
    if (SUCCEEDED(buf->Lock(&data, nullptr, &curLen)) && data) {
        const uint32_t stride = std::max(m_defaultStride, m_codedWidth);
        const size_t minNeeded = static_cast<size_t>(stride) * m_codedHeight +
                                 static_cast<size_t>(stride) * (m_visibleHeight / 2);
        if (curLen >= minNeeded) {
            DecodedNV12Frame frame{};
            frame.yPlane   = data;
            frame.yStride  = stride;
            frame.uvPlane  = data + static_cast<size_t>(stride) * m_codedHeight;
            frame.uvStride = stride;
            frame.width    = m_visibleWidth;
            frame.height   = m_visibleHeight;
            frame.timestamp100ns = pts;

            onDecoded(frame);
        }
        buf->Unlock();
        return true;
    }

    return false;
}

} // namespace phonecam
