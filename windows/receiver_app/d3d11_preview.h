#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <vector>

namespace phonecam {

using Microsoft::WRL::ComPtr;

// Hardware-accelerated Direct3D11 NV12 preview renderer for a Win32 HWND
class D3D11Preview {
public:
    D3D11Preview() = default;
    ~D3D11Preview() { Shutdown(); }

    D3D11Preview(const D3D11Preview&) = delete;
    D3D11Preview& operator=(const D3D11Preview&) = delete;

    bool Initialize(HWND hwnd);
    void Shutdown();
    void Resize(uint32_t width, uint32_t height);

    // Thread-safe: called from decoder thread with latest NV12 frame
    void SubmitNV12(
        const uint8_t* yPlane, uint32_t yStride,
        const uint8_t* uvPlane, uint32_t uvStride,
        uint32_t width, uint32_t height);

    void ClearFrame();

    // Called on UI timer/WM_PAINT thread
    void Render();

private:
    bool CreateShaders();
    bool EnsureNV12Textures(uint32_t width, uint32_t height);
    bool CreateRenderTarget();

    HWND m_hwnd = nullptr;
    uint32_t m_viewW = 1;
    uint32_t m_viewH = 1;

    ComPtr<ID3D11Device>           m_device;
    ComPtr<ID3D11DeviceContext>    m_context;
    ComPtr<IDXGISwapChain>         m_swapChain;
    ComPtr<ID3D11RenderTargetView> m_rtv;

    ComPtr<ID3D11VertexShader>     m_vs;
    ComPtr<ID3D11PixelShader>      m_ps;
    ComPtr<ID3D11SamplerState>     m_sampler;

    ComPtr<ID3D11Texture2D>          m_texY;
    ComPtr<ID3D11Texture2D>          m_texUV;
    ComPtr<ID3D11ShaderResourceView> m_srvY;
    ComPtr<ID3D11ShaderResourceView> m_srvUV;
    uint32_t m_texW = 0;
    uint32_t m_texH = 0;

    std::mutex m_frameMutex;
    std::vector<uint8_t> m_pendingNV12;
    uint32_t m_pendingW = 0;
    uint32_t m_pendingH = 0;
    bool m_hasNewFrame = false;
    bool m_hasFrame = false;
};

} // namespace phonecam
