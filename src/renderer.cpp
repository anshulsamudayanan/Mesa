#include "renderer.h"

#include "shaders.h"

#include <vector>

namespace lw {

namespace {

struct FrameConstants {  // matches LiteWallConstants (b0)
    float time, timeDelta;
    float resolution[2];
    float offset[2];
    float frame, pad0;
};

struct VideoConstants {  // matches VideoConstants (b1)
    float uvRect[4];
    float yuv[3][4];
    float uvLimit[4];
};

bool IsDeviceLost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

}  // namespace

bool Renderer::CreateDevice() {
    if (device_) return true;
    deviceLost_ = false;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    // VIDEO_SUPPORT lets Media Foundation decode straight into our device.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = E_FAIL;
    for (int attempt = 0; attempt < 3 && FAILED(hr); ++attempt) {
        D3D_DRIVER_TYPE type = attempt < 2 ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP;
        UINT f = attempt == 0 ? flags : static_cast<UINT>(D3D11_CREATE_DEVICE_BGRA_SUPPORT);
        hr = D3D11CreateDevice(nullptr, type, nullptr, f, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, device_.Put(), nullptr, ctx_.Put());
    }
    if (FAILED(hr)) { Log(L"D3D11CreateDevice failed 0x%08lx", hr); return false; }

    // MF decodes on its own threads using our device.
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice1> dxgiDevice;
    if (SUCCEEDED(device_.As(dxgiDevice))) {
        dxgiDevice->SetMaximumFrameLatency(1);       // never queue frames
        dxgiDevice->SetGPUThreadPriority(-7);        // yield the GPU to foreground apps
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.Put()))) {
            DXGI_ADAPTER_DESC ad{};
            if (SUCCEEDED(adapter->GetDesc(&ad))) wcsncpy_s(adapterName_, ad.Description, _TRUNCATE);
            adapter->GetParent(__uuidof(IDXGIFactory2), factory_.PutVoid());
        }
    }
    if (!factory_ || !EnsureCommon()) { ReleaseDevice(); return false; }
    return true;
}

void Renderer::ReleaseDevice() {
    if (ctx_) { ctx_->ClearState(); ctx_->Flush(); }
    wallpaperPS_.Reset(); nv12PS_.Reset(); rgbPS_.Reset(); vs_.Reset();
    frameCB_.Reset(); videoCB_.Reset(); sampler_.Reset();
    factory_.Reset(); ctx_.Reset(); device_.Reset();
}

bool Renderer::EnsureCommon() {
    std::vector<uint8_t> code;
    std::string err;
    if (!CompileShader(kFullscreenVS, "vs_main", "vs_4_0", code, &err)) {
        Log(L"VS compile failed: %hs", err.c_str());
        return false;
    }
    if (FAILED(device_->CreateVertexShader(code.data(), code.size(), nullptr, vs_.Put()))) return false;

    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = sizeof(FrameConstants);
    if (FAILED(device_->CreateBuffer(&bd, nullptr, frameCB_.Put()))) return false;
    bd.ByteWidth = sizeof(VideoConstants);
    if (FAILED(device_->CreateBuffer(&bd, nullptr, videoCB_.Put()))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(device_->CreateSamplerState(&sd, sampler_.Put()));
}

bool Renderer::EnsureVideoShaders() {
    if (nv12PS_ && rgbPS_) return true;
    std::vector<uint8_t> code;
    std::string err;
    if (!CompileShader(kVideoPS, "ps_nv12", "ps_4_0", code, &err) ||
        FAILED(device_->CreatePixelShader(code.data(), code.size(), nullptr, nv12PS_.Put()))) {
        Log(L"video PS compile failed: %hs", err.c_str());
        return false;
    }
    if (!CompileShader(kVideoPS, "ps_rgb", "ps_4_0", code, &err) ||
        FAILED(device_->CreatePixelShader(code.data(), code.size(), nullptr, rgbPS_.Put()))) {
        return false;
    }
    UnloadShaderCompiler();
    return true;
}

namespace {
void ScaledSize(const RenderTarget& t, float renderScale, UINT& w, UINT& h) {
    const UINT fullW = static_cast<UINT>(t.rect.right - t.rect.left);
    const UINT fullH = static_cast<UINT>(t.rect.bottom - t.rect.top);
    if (renderScale < 0.25f) renderScale = 0.25f;
    if (renderScale > 1.0f) renderScale = 1.0f;
    w = static_cast<UINT>(static_cast<float>(fullW) * renderScale);
    h = static_cast<UINT>(static_cast<float>(fullH) * renderScale);
    if (w < 16) w = 16;
    if (h < 16) h = 16;
}
}  // namespace

bool Renderer::ResizeTarget(RenderTarget& t, float renderScale) {
    if (!device_ || !t.swap) return false;
    UINT w = 0, h = 0;
    ScaledSize(t, renderScale, w, h);
    if (w == t.width && h == t.height) return true;
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    t.rtv.Reset();
    if (FAILED(t.swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) return false;
    t.width = w;
    t.height = h;
    ComPtr<ID3D11Texture2D> back;
    if (FAILED(t.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.PutVoid()))) return false;
    return SUCCEEDED(device_->CreateRenderTargetView(back.Get(), nullptr, t.rtv.Put()));
}

bool Renderer::RenderShaderToPixels(const std::string& fullSource, UINT w, UINT h, float time,
                                    std::vector<uint8_t>& bgra, std::string* errors) {
    if (!device_) return false;
    std::vector<uint8_t> code;
    const bool ok = CompileShader(fullSource, "litewall_ps_main", "ps_4_0", code, errors);
    UnloadShaderCompiler();
    ComPtr<ID3D11PixelShader> ps;
    if (!ok || FAILED(device_->CreatePixelShader(code.data(), code.size(), nullptr, ps.Put()))) return false;
    ComPtr<ID3D11PixelShader> saved = wallpaperPS_;
    wallpaperPS_ = ps;
    RenderTarget t;
    ComPtr<ID3D11Texture2D> tex;
    UINT rw = 0, rh = 0;
    bool drawn = CreateOffscreenTarget(t, w, h, tex);
    if (drawn) {
        // Origin at the virtual screen's corner so iOffset is zero.
        const LONG vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        t.rect = {vx, vy, vx + static_cast<LONG>(w), vy + static_cast<LONG>(h)};
        drawn = DrawShader(t, time, 1.0f / 30.0f, time * 30.0f) && Readback(tex.Get(), bgra, rw, rh);
    }
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    wallpaperPS_ = saved;
    return drawn;
}

bool Renderer::CreateTarget(RenderTarget& t, bool bitblt, float renderScale) {
    if (!device_) return false;
    ScaledSize(t, renderScale, t.width, t.height);

    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = t.width;
    d.Height = t.height;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.Scaling = DXGI_SCALING_STRETCH;    // DWM upscales when renderScale < 1
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    HRESULT hr = E_FAIL;
    if (!bitblt) {
        // Flip model: cheapest presentation path (no extra copy).
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.BufferCount = 2;
        hr = factory_->CreateSwapChainForHwnd(device_.Get(), t.wnd, &d, nullptr, nullptr, t.swap.Put());
    }
    if (FAILED(hr)) {
        // Bit-blt model: required for layered windows (24H2) and old drivers.
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        d.BufferCount = 1;
        hr = factory_->CreateSwapChainForHwnd(device_.Get(), t.wnd, &d, nullptr, nullptr, t.swap.Put());
    }
    if (FAILED(hr)) { Log(L"CreateSwapChainForHwnd failed 0x%08lx", hr); return false; }
    factory_->MakeWindowAssociation(t.wnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    ComPtr<ID3D11Texture2D> back;
    if (FAILED(t.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.PutVoid()))) return false;
    return SUCCEEDED(device_->CreateRenderTargetView(back.Get(), nullptr, t.rtv.Put()));
}

bool Renderer::CreateOffscreenTarget(RenderTarget& t, UINT w, UINT h, ComPtr<ID3D11Texture2D>& texture) {
    if (!device_) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, texture.Put()))) return false;
    t.width = w;
    t.height = h;
    t.rect = {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    return SUCCEEDED(device_->CreateRenderTargetView(texture.Get(), nullptr, t.rtv.Put()));
}

bool Renderer::Readback(ID3D11Texture2D* texture, std::vector<uint8_t>& bgra, UINT& w, UINT& h) {
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, staging.Put()))) return false;
    ctx_->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    w = td.Width;
    h = td.Height;
    bgra.resize(static_cast<size_t>(w) * h * 4);
    for (UINT y = 0; y < h; ++y) {
        memcpy(&bgra[static_cast<size_t>(y) * w * 4], static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, static_cast<size_t>(w) * 4);
    }
    ctx_->Unmap(staging.Get(), 0);
    return true;
}

void Renderer::ReleaseTarget(RenderTarget& t) {
    if (ctx_) ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    t.rtv.Reset();
    t.swap.Reset();
}

bool Renderer::SetWallpaperShader(const std::string& fullSource, std::string* errors) {
    if (!device_) return false;
    std::vector<uint8_t> code;
    bool ok = CompileShader(fullSource, "litewall_ps_main", "ps_4_0", code, errors);
    UnloadShaderCompiler();   // free ~4 MB of compiler code right away
    if (!ok) return false;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(device_->CreatePixelShader(code.data(), code.size(), nullptr, ps.Put()))) {
        if (errors) *errors = "CreatePixelShader failed.";
        return false;
    }
    wallpaperPS_ = ps;
    return true;
}

void Renderer::BeginTarget(RenderTarget& t) {
    ID3D11RenderTargetView* rtv = t.rtv.Get();
    ctx_->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(t.width), static_cast<float>(t.height), 0.0f, 1.0f};
    ctx_->RSSetViewports(1, &vp);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->IASetInputLayout(nullptr);
    ctx_->VSSetShader(vs_.Get(), nullptr, 0);
}

bool Renderer::DrawShader(RenderTarget& t, float time, float dt, float frame) {
    if (!device_ || !t.rtv || !wallpaperPS_) return false;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(frameCB_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        FrameConstants c{};
        c.time = time;
        c.timeDelta = dt;
        c.resolution[0] = static_cast<float>(t.width);
        c.resolution[1] = static_cast<float>(t.height);
        // Offset in render-target pixels so patterns can line up across monitors.
        const float sx = static_cast<float>(t.width) / static_cast<float>(t.rect.right - t.rect.left);
        c.offset[0] = static_cast<float>(t.rect.left - GetSystemMetrics(SM_XVIRTUALSCREEN)) * sx;
        c.offset[1] = static_cast<float>(t.rect.top - GetSystemMetrics(SM_YVIRTUALSCREEN)) * sx;
        c.frame = frame;
        memcpy(m.pData, &c, sizeof(c));
        ctx_->Unmap(frameCB_.Get(), 0);
    }
    if (SUCCEEDED(ctx_->Map(videoCB_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        VideoConstants vc{};
        vc.uvRect[0] = vc.uvRect[1] = 1.0f;
        memcpy(m.pData, &vc, sizeof(vc));
        ctx_->Unmap(videoCB_.Get(), 0);
    }
    BeginTarget(t);
    ID3D11Buffer* cbs[2] = {frameCB_.Get(), videoCB_.Get()};
    ctx_->VSSetConstantBuffers(0, 2, cbs);
    ctx_->PSSetConstantBuffers(0, 2, cbs);
    ctx_->PSSetShader(wallpaperPS_.Get(), nullptr, 0);
    ctx_->Draw(3, 0);
    return true;
}

bool Renderer::DrawVideo(RenderTarget& t, const VideoFrameView& v, VideoFit fit) {
    if (!device_ || !t.rtv || !v.srv0 || !EnsureVideoShaders()) return false;

    // UV transform for fitting: uv = screenUV * scale + offset.
    const float targetAspect = static_cast<float>(t.width) / static_cast<float>(t.height);
    const float videoAspect = static_cast<float>(v.width) / static_cast<float>(v.height);
    float sx = 1.0f, sy = 1.0f;
    if (fit == VideoFit::Cover) {
        if (videoAspect > targetAspect) sx = targetAspect / videoAspect;   // crop sides
        else sy = videoAspect / targetAspect;                              // crop top/bottom
    } else if (fit == VideoFit::Contain) {
        if (videoAspect > targetAspect) sy = videoAspect / targetAspect;   // letterbox
        else sx = targetAspect / videoAspect;                              // pillarbox
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(videoCB_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        VideoConstants vc{};
        vc.uvRect[0] = sx * v.uvMax[0];
        vc.uvRect[1] = sy * v.uvMax[1];
        vc.uvRect[2] = (0.5f - 0.5f * sx) * v.uvMax[0];
        vc.uvRect[3] = (0.5f - 0.5f * sy) * v.uvMax[1];
        vc.uvLimit[0] = v.uvMax[0];
        vc.uvLimit[1] = v.uvMax[1];
        memcpy(vc.yuv, v.yuvRows, sizeof(vc.yuv));
        memcpy(m.pData, &vc, sizeof(vc));
        ctx_->Unmap(videoCB_.Get(), 0);
    }
    BeginTarget(t);
    ID3D11Buffer* cbs[2] = {frameCB_.Get(), videoCB_.Get()};
    ctx_->VSSetConstantBuffers(0, 2, cbs);
    ctx_->PSSetConstantBuffers(0, 2, cbs);
    ID3D11ShaderResourceView* srvs[2] = {v.srv0, v.srv1};
    ctx_->PSSetShaderResources(0, v.nv12 ? 2 : 1, srvs);
    ID3D11SamplerState* s = sampler_.Get();
    ctx_->PSSetSamplers(0, 1, &s);
    ctx_->PSSetShader(v.nv12 ? nv12PS_.Get() : rgbPS_.Get(), nullptr, 0);
    ctx_->Draw(3, 0);
    ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
    ctx_->PSSetShaderResources(0, 2, none);
    return true;
}

void Renderer::DrawBlack(RenderTarget& t) {
    if (!device_ || !t.rtv) return;
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ctx_->ClearRenderTargetView(t.rtv.Get(), black);
}

bool Renderer::Present(RenderTarget& t) {
    if (!t.swap) return false;
    // Pacing comes from our waitable timer, so present without vsync blocking.
    HRESULT hr = t.swap->Present(0, 0);
    if (IsDeviceLost(hr)) {
        Log(L"Device lost 0x%08lx", hr);
        deviceLost_ = true;
        return false;
    }
    return SUCCEEDED(hr);
}

}  // namespace lw
