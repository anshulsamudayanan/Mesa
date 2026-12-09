// Mesa - Direct3D 11 renderer: one device, one swap chain per monitor window.
#pragma once

#include "common.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <string>
#include <vector>

namespace mesa {

struct RenderTarget {
    HWND wnd = nullptr;
    HMONITOR monitor = nullptr;
    RECT rect{};            // monitor rect in screen pixels
    UINT width = 0, height = 0;  // swap chain size (rect * render scale)
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool occluded = false;  // covered by a maximized/fullscreen window
};

enum class VideoFit { Cover, Contain, Stretch };

struct VideoFrameView {
    ID3D11ShaderResourceView* srv0 = nullptr;  // Y (NV12) or RGB
    ID3D11ShaderResourceView* srv1 = nullptr;  // UV (NV12) or null
    UINT width = 0, height = 0;
    bool nv12 = true;
    float uvMax[2] = {1.0f, 1.0f};  // picture area within a padded decoder texture
    float yuvRows[3][4] = {};  // YUV->RGB matrix rows, w = constant offset
};

class Renderer {
public:
    ~Renderer() { ReleaseDevice(); }

    bool CreateDevice();
    void ReleaseDevice();
    bool HasDevice() const { return static_cast<bool>(device_); }
    ID3D11Device* Device() const { return device_.Get(); }
    bool DeviceLost() const { return deviceLost_; }

    bool CreateTarget(RenderTarget& t, bool bitblt, float renderScale);
    void ReleaseTarget(RenderTarget& t);
    // Applies a new render scale to an existing swap chain (ResizeBuffers).
    bool ResizeTarget(RenderTarget& t, float renderScale);
    // Renders one frame of a wallpaper shader at `time` into BGRA pixels
    // (thumbnails). The active wallpaper shader is left untouched.
    bool RenderShaderToPixels(const std::string& fullSource, UINT w, UINT h, float time, std::vector<uint8_t>& bgra,
                              std::string* errors);
    // Offscreen target (no window) for --selftest; `texture` receives the color buffer.
    bool CreateOffscreenTarget(RenderTarget& t, UINT w, UINT h, ComPtr<ID3D11Texture2D>& texture);
    // Copies a render target texture to CPU memory as tightly packed BGRA rows.
    bool Readback(ID3D11Texture2D* texture, std::vector<uint8_t>& bgra, UINT& w, UINT& h);
    const wchar_t* AdapterName() const { return adapterName_; }

    // Wallpaper shader (already wrapped by BuildWallpaperShader).
    bool SetWallpaperShader(const std::string& fullSource, std::string* errors);
    bool HasWallpaperShader() const { return static_cast<bool>(wallpaperPS_); }

    bool DrawShader(RenderTarget& t, float time, float dt, float frame);
    bool DrawVideo(RenderTarget& t, const VideoFrameView& v, VideoFit fit);
    void DrawBlack(RenderTarget& t);
    bool Present(RenderTarget& t);

    // Drops cached shader objects (e.g. when switching wallpaper source).
    void ReleaseWallpaperShader() { wallpaperPS_.Reset(); }

private:
    bool EnsureCommon();
    bool EnsureVideoShaders();
    void BeginTarget(RenderTarget& t);

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGIFactory2> factory_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> wallpaperPS_;
    ComPtr<ID3D11PixelShader> nv12PS_, rgbPS_;
    ComPtr<ID3D11Buffer> frameCB_, videoCB_;
    ComPtr<ID3D11SamplerState> sampler_;
    bool deviceLost_ = false;
    wchar_t adapterName_[128] = {};
};

}  // namespace mesa
