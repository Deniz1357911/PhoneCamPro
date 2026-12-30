#include "d3d11_preview.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <cstring>

namespace phonecam {

static const char* kNv12ShaderSource = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv  = p;
    return o;
}

Texture2D<float>  gTexY  : register(t0);
Texture2D<float2> gTexUV : register(t1);
SamplerState      gSamp  : register(s0);

float4 PSMain(VSOut i) : SV_Target {
    // BT.709 limited-range NV12 -> RGB conversion
    float y  = gTexY.Sample(gSamp, i.uv);
    float2 uv = gTexUV.Sample(gSamp, i.uv);

    float Y = (y - 16.0 / 255.0) * 1.16438356;
    float U = uv.x - 0.5;
    float V = uv.y - 0.5;

    float r = saturate(Y + 1.792741 * V);
    float g = saturate(Y - 0.213249 * U - 0.532909 * V);
    float b = saturate(Y + 2.112402 * U);
    return float4(r, g, b, 1.0);
}
)";

bool D3D11Preview::Initialize(HWND hwnd) {
    Shutdown();
    m_hwnd = hwnd;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    m_viewW = std::max<uint32_t>(1u, static_cast<uint32_t>(rc.right - rc.left));
    m_viewH = std::max<uint32_t>(1u, static_cast<uint32_t>(rc.bottom - rc.top));

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2;
    scd.BufferDesc.Width = m_viewW;
    scd.BufferDesc.Height = m_viewH;
    scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        &fl, 1, D3D11_SDK_VERSION,
        &scd, &m_swapChain, &m_device, nullptr, &m_context);

    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
            &fl, 1, D3D11_SDK_VERSION,
            &scd, &m_swapChain, &m_device, nullptr, &m_context);
        if (FAILED(hr)) return false;
    }

    if (!CreateRenderTarget() || !CreateShaders()) {
        Shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(m_device->CreateSamplerState(&sd, &m_sampler))) {
        Shutdown();
        return false;
    }

    return true;
}

void D3D11Preview::Shutdown() {
    m_srvY.Reset();
    m_srvUV.Reset();
    m_texY.Reset();
    m_texUV.Reset();
    m_sampler.Reset();
    m_ps.Reset();
    m_vs.Reset();
    m_rtv.Reset();
    m_swapChain.Reset();
    m_context.Reset();
    m_device.Reset();
    m_texW = 0;
    m_texH = 0;
}

bool D3D11Preview::CreateRenderTarget() {
    m_rtv.Reset();
    ComPtr<ID3D11Texture2D> backBuf;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf)))) return false;
    return SUCCEEDED(m_device->CreateRenderTargetView(backBuf.Get(), nullptr, &m_rtv));
}

bool D3D11Preview::CreateShaders() {
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    HRESULT hr = D3DCompile(
        kNv12ShaderSource, std::strlen(kNv12ShaderSource),
        nullptr, nullptr, nullptr, "VSMain", "vs_4_0", 0, 0, &vsBlob, &errBlob);
    if (FAILED(hr)) return false;

    hr = D3DCompile(
        kNv12ShaderSource, std::strlen(kNv12ShaderSource),
        nullptr, nullptr, nullptr, "PSMain", "ps_4_0", 0, 0, &psBlob, &errBlob);
    if (FAILED(hr)) return false;

    if (FAILED(m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs))) {
        return false;
    }
    if (FAILED(m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps))) {
        return false;
    }
    return true;
}

void D3D11Preview::Resize(uint32_t width, uint32_t height) {
    if (!m_swapChain || width == 0 || height == 0) return;
    m_viewW = width;
    m_viewH = height;
    m_rtv.Reset();
    if (SUCCEEDED(m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
        CreateRenderTarget();
    }
}

bool D3D11Preview::EnsureNV12Textures(uint32_t width, uint32_t height) {
    if (m_texY && m_texUV && m_texW == width && m_texH == height) return true;

    m_srvY.Reset();
    m_srvUV.Reset();
    m_texY.Reset();
    m_texUV.Reset();

    D3D11_TEXTURE2D_DESC descY{};
    descY.Width = width;
    descY.Height = height;
    descY.MipLevels = 1;
    descY.ArraySize = 1;
    descY.Format = DXGI_FORMAT_R8_UNORM;
    descY.SampleDesc.Count = 1;
    descY.Usage = D3D11_USAGE_DYNAMIC;
    descY.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    descY.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    if (FAILED(m_device->CreateTexture2D(&descY, nullptr, &m_texY))) return false;
    if (FAILED(m_device->CreateShaderResourceView(m_texY.Get(), nullptr, &m_srvY))) return false;

    D3D11_TEXTURE2D_DESC descUV = descY;
    descUV.Width = width / 2;
    descUV.Height = height / 2;
    descUV.Format = DXGI_FORMAT_R8G8_UNORM;

    if (FAILED(m_device->CreateTexture2D(&descUV, nullptr, &m_texUV))) return false;
    if (FAILED(m_device->CreateShaderResourceView(m_texUV.Get(), nullptr, &m_srvUV))) return false;

    m_texW = width;
    m_texH = height;
    return true;
}

void D3D11Preview::SubmitNV12(
    const uint8_t* yPlane, uint32_t yStride,
    const uint8_t* uvPlane, uint32_t uvStride,
    uint32_t width, uint32_t height)
{
    if (!yPlane || !uvPlane || width < 2 || height < 2) return;
    const size_t ySize  = static_cast<size_t>(width) * height;
    const size_t uvSize = static_cast<size_t>(width) * (height / 2);

    std::lock_guard<std::mutex> lock(m_frameMutex);
    m_pendingNV12.resize(ySize + uvSize);

    uint8_t* dstY = m_pendingNV12.data();
    if (yStride == width) {
        std::memcpy(dstY, yPlane, ySize);
    } else {
        for (uint32_t r = 0; r < height; ++r) {
            std::memcpy(dstY + static_cast<size_t>(r) * width,
                        yPlane + static_cast<size_t>(r) * yStride, width);
        }
    }

    uint8_t* dstUV = dstY + ySize;
    const uint32_t uvRows = height / 2;
    if (uvStride == width) {
        std::memcpy(dstUV, uvPlane, uvSize);
    } else {
        for (uint32_t r = 0; r < uvRows; ++r) {
            std::memcpy(dstUV + static_cast<size_t>(r) * width,
                        uvPlane + static_cast<size_t>(r) * uvStride, width);
        }
    }

    m_pendingW = width;
    m_pendingH = height;
    m_hasNewFrame = true;
    m_hasFrame = true;
}

void D3D11Preview::ClearFrame() {
    std::lock_guard<std::mutex> lock(m_frameMutex);
    m_hasFrame = false;
    m_hasNewFrame = false;
}

void D3D11Preview::Render() {
    if (!m_context || !m_rtv || !m_swapChain) return;

    // Upload latest frame if updated
    uint32_t frameW = m_texW;
    uint32_t frameH = m_texH;
    bool hasFrame = false;
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        hasFrame = m_hasFrame;
        if (m_hasNewFrame && m_pendingW >= 2 && m_pendingH >= 2) {
            if (EnsureNV12Textures(m_pendingW, m_pendingH)) {
                D3D11_MAPPED_SUBRESOURCE mapY{};
                if (SUCCEEDED(m_context->Map(m_texY.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapY))) {
                    const uint8_t* srcY = m_pendingNV12.data();
                    uint8_t* dstY = static_cast<uint8_t*>(mapY.pData);
                    for (uint32_t r = 0; r < m_pendingH; ++r) {
                        std::memcpy(dstY + static_cast<size_t>(r) * mapY.RowPitch,
                                    srcY + static_cast<size_t>(r) * m_pendingW, m_pendingW);
                    }
                    m_context->Unmap(m_texY.Get(), 0);
                }

                D3D11_MAPPED_SUBRESOURCE mapUV{};
                if (SUCCEEDED(m_context->Map(m_texUV.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapUV))) {
                    const uint8_t* srcUV = m_pendingNV12.data() + static_cast<size_t>(m_pendingW) * m_pendingH;
                    uint8_t* dstUV = static_cast<uint8_t*>(mapUV.pData);
                    const uint32_t uvRows = m_pendingH / 2;
                    for (uint32_t r = 0; r < uvRows; ++r) {
                        std::memcpy(dstUV + static_cast<size_t>(r) * mapUV.RowPitch,
                                    srcUV + static_cast<size_t>(r) * m_pendingW, m_pendingW);
                    }
                    m_context->Unmap(m_texUV.Get(), 0);
                }
            }
            frameW = m_texW;
            frameH = m_texH;
            m_hasNewFrame = false;
        }
    }

    const float clearColor[4] = { 0.07f, 0.08f, 0.11f, 1.0f };
    m_context->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);
    m_context->ClearRenderTargetView(m_rtv.Get(), clearColor);

    if (hasFrame && m_srvY && m_srvUV && frameW > 0 && frameH > 0) {
        // Aspect-ratio preserving viewport (letterbox/pillarbox)
        float srcAspect = static_cast<float>(frameW) / static_cast<float>(frameH);
        float dstAspect = static_cast<float>(m_viewW) / static_cast<float>(m_viewH);
        float vpW = static_cast<float>(m_viewW);
        float vpH = static_cast<float>(m_viewH);
        float vpX = 0.0f;
        float vpY = 0.0f;

        if (dstAspect > srcAspect) {
            vpW = vpH * srcAspect;
            vpX = (static_cast<float>(m_viewW) - vpW) * 0.5f;
        } else {
            vpH = vpW / srcAspect;
            vpY = (static_cast<float>(m_viewH) - vpH) * 0.5f;
        }

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = vpX;
        vp.TopLeftY = vpY;
        vp.Width    = vpW;
        vp.Height   = vpH;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        m_context->RSSetViewports(1, &vp);

        m_context->IASetInputLayout(nullptr);
        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_context->VSSetShader(m_vs.Get(), nullptr, 0);
        m_context->PSSetShader(m_ps.Get(), nullptr, 0);

        ID3D11ShaderResourceView* srvs[2] = { m_srvY.Get(), m_srvUV.Get() };
        m_context->PSSetShaderResources(0, 2, srvs);
        m_context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());

        m_context->Draw(3, 0);

        ID3D11ShaderResourceView* nulls[2] = { nullptr, nullptr };
        m_context->PSSetShaderResources(0, 2, nulls);
    }

    m_swapChain->Present(0, 0);
}

} // namespace phonecam
