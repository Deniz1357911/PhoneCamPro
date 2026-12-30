#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "../../common/protocol.h"

namespace phonecam {

using Microsoft::WRL::ComPtr;

struct DecodedNV12Frame {
    const uint8_t* yPlane   = nullptr;
    uint32_t       yStride  = 0;
    const uint8_t* uvPlane  = nullptr;
    uint32_t       uvStride = 0;
    uint32_t       width    = 0; // Visible width (cropped to display aperture)
    uint32_t       height   = 0; // Visible height (cropped to display aperture)
    int64_t        timestamp100ns = 0;
};

class MfVideoDecoder {
public:
    MfVideoDecoder() = default;
    ~MfVideoDecoder() { Shutdown(); }

    MfVideoDecoder(const MfVideoDecoder&) = delete;
    MfVideoDecoder& operator=(const MfVideoDecoder&) = delete;

    // Initialize decoder for H.264 or HEVC. Optionally pass a D3D11 device for DXVA GPU acceleration.
    bool Initialize(CodecType codec, uint32_t width, uint32_t height, uint32_t fps, ID3D11Device* d3dDevice = nullptr);
    void Shutdown();

    // Feed an Annex-B encoded access unit; invokes callback synchronously for every decoded NV12 frame.
    bool DecodeFrame(
        const uint8_t* annexBData,
        uint32_t dataSize,
        int64_t timestamp100ns,
        bool isKeyframe,
        const std::function<void(const DecodedNV12Frame&)>& onDecoded);

    void Flush();

    bool IsHardwareAccelerated() const { return m_usingD3D11; }
    std::wstring GetDecoderName() const { return m_decoderName; }
    uint32_t GetOutputWidth() const { return m_visibleWidth; }
    uint32_t GetOutputHeight() const { return m_visibleHeight; }

private:
    bool ConfigureTypes(CodecType codec, uint32_t width, uint32_t height, uint32_t fps);
    bool SelectNV12OutputType();
    void UpdateOutputGeometry(IMFMediaType* outType);
    bool DrainOutputs(const std::function<void(const DecodedNV12Frame&)>& onDecoded);
    bool ExtractSampleToCallback(IMFSample* sample, const std::function<void(const DecodedNV12Frame&)>& onDecoded);
    bool EnsureStagingTexture(uint32_t texW, uint32_t texH, DXGI_FORMAT fmt);

    ComPtr<IMFTransform>         m_decoder;
    ComPtr<IMFMediaEventGenerator> m_asyncGen;
    ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    ComPtr<ID3D11Device>         m_d3dDevice;
    ComPtr<ID3D11DeviceContext>  m_d3dContext;
    ComPtr<ID3D11Texture2D>      m_stagingTex;
    uint32_t m_stagingW = 0;
    uint32_t m_stagingH = 0;
    DXGI_FORMAT m_stagingFmt = DXGI_FORMAT_UNKNOWN;

    bool m_initialized = false;
    bool m_isAsync = false;
    bool m_usingD3D11 = false;
    bool m_providesSamples = false;

    CodecType m_codec = CODEC_H264;
    uint32_t m_codedWidth   = 1920;
    uint32_t m_codedHeight  = 1080;
    uint32_t m_visibleWidth = 1920;
    uint32_t m_visibleHeight = 1080;
    uint32_t m_defaultStride = 1920;
    uint32_t m_fps = 60;
    std::wstring m_decoderName;
    std::vector<uint8_t> m_nv12CopyBuf;
};

} // namespace phonecam
