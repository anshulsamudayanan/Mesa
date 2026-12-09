#include "video.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <vector>

namespace mesa {

namespace {

// --- Media Foundation, loaded on demand ---------------------------------------
using MFStartupFn = HRESULT(WINAPI*)(ULONG, DWORD);
using MFShutdownFn = HRESULT(WINAPI*)();
using MFCreateAttributesFn = HRESULT(WINAPI*)(IMFAttributes**, UINT32);
using MFCreateMediaTypeFn = HRESULT(WINAPI*)(IMFMediaType**);
using MFCreateDXGIDeviceManagerFn = HRESULT(WINAPI*)(UINT*, IMFDXGIDeviceManager**);
using MFCreateSourceReaderFromURLFn = HRESULT(WINAPI*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);
using MFTEnumExFn = HRESULT(WINAPI*)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*, const MFT_REGISTER_TYPE_INFO*,
                                     IMFActivate***, UINT32*);

struct MfApi {
    HMODULE plat = nullptr, rw = nullptr;
    MFStartupFn Startup = nullptr;
    MFShutdownFn Shutdown = nullptr;
    MFCreateAttributesFn CreateAttributes = nullptr;
    MFCreateMediaTypeFn CreateMediaType = nullptr;
    MFCreateDXGIDeviceManagerFn CreateDXGIDeviceManager = nullptr;
    MFCreateSourceReaderFromURLFn CreateSourceReaderFromURL = nullptr;
    MFTEnumExFn TEnumEx = nullptr;   // optional, diagnostics only
    bool started = false;
} g_mf;

template <class T>
T Proc(HMODULE m, const char* name) {
    return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

// Reference-counted: the wallpaper's decoder and a thumbnail grab may overlap.
int g_mfRefs = 0;

bool MfStart() {
    if (g_mf.started) { ++g_mfRefs; return true; }
    if (!g_mf.plat) {
        // The DLLs stay loaded once used: unloading mfplat while its work
        // queues wind down is unsafe, and the code pages are shared anyway.
        g_mf.plat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        g_mf.rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!g_mf.plat || !g_mf.rw) return false;
        g_mf.Startup = Proc<MFStartupFn>(g_mf.plat, "MFStartup");
        g_mf.Shutdown = Proc<MFShutdownFn>(g_mf.plat, "MFShutdown");
        g_mf.CreateAttributes = Proc<MFCreateAttributesFn>(g_mf.plat, "MFCreateAttributes");
        g_mf.CreateMediaType = Proc<MFCreateMediaTypeFn>(g_mf.plat, "MFCreateMediaType");
        g_mf.CreateDXGIDeviceManager = Proc<MFCreateDXGIDeviceManagerFn>(g_mf.plat, "MFCreateDXGIDeviceManager");
        g_mf.CreateSourceReaderFromURL = Proc<MFCreateSourceReaderFromURLFn>(g_mf.rw, "MFCreateSourceReaderFromURL");
        g_mf.TEnumEx = Proc<MFTEnumExFn>(g_mf.plat, "MFTEnumEx");
    }
    if (!g_mf.Startup || !g_mf.Shutdown || !g_mf.CreateAttributes || !g_mf.CreateMediaType ||
        !g_mf.CreateDXGIDeviceManager || !g_mf.CreateSourceReaderFromURL) {
        return false;
    }
    g_mf.started = SUCCEEDED(g_mf.Startup(MF_VERSION, MFSTARTUP_LITE));   // no sockets needed
    if (g_mf.started) g_mfRefs = 1;
    return g_mf.started;
}

void MfStop() {
    if (g_mf.started && --g_mfRefs <= 0) { g_mf.Shutdown(); g_mf.started = false; g_mfRefs = 0; }
}

template <class T>
void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

std::string HrText(const char* what, HRESULT hr) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s (0x%08lX)", what, static_cast<unsigned long>(hr));
    return buf;
}

}  // namespace

bool VideoSource::Open(const std::wstring& path, ID3D11Device* device, std::string* error, bool allowHardware) {
    Close();
    if (!device) { if (error) *error = "No Direct3D device."; return false; }
    if (!MfStart()) { if (error) *error = "Media Foundation is not available on this system."; return false; }
    mfStarted_ = true;
    device_ = ComPtr<ID3D11Device>();
    device->AddRef();
    *device_.Put() = device;
    device_->GetImmediateContext(ctx_.Put());

    // Hardware first; software decoding as a fallback (e.g. WARP / no DXVA).
    std::string err;
    bool ok = allowHardware && OpenReader(path, true, &err);
    if (!ok) {
        Log(L"Hardware video path failed: %hs - trying software", err.c_str());
        ok = OpenReader(path, false, &err);
    }
    if (!ok) {
        if (error) *error = err;
        Close();
        return false;
    }
    return true;
}

bool VideoSource::OpenReader(const std::wstring& path, bool hardware, std::string* error) {
    SafeRelease(heldSample_);
    SafeRelease(reader_);
    SafeRelease(manager_);
    frameTex_.Reset(); srv0_.Reset(); srv1_.Reset();
    haveFrame_ = false;
    hardware_ = hardware;

    ComPtr<IMFAttributes> attr;
    HRESULT hr = g_mf.CreateAttributes(attr.Put(), 4);
    if (FAILED(hr)) { *error = HrText("MFCreateAttributes failed", hr); return false; }
    // Note: MF_LOW_LATENCY is deliberately not set. It stops the decoder from
    // holding frames for reordering, which breaks typical B-frame encodes on
    // some hardware decoders (black/garbled output).
    if (hardware) {
        UINT token = 0;
        hr = g_mf.CreateDXGIDeviceManager(&token, &manager_);
        if (SUCCEEDED(hr)) hr = manager_->ResetDevice(device_.Get(), token);
        if (FAILED(hr)) { *error = HrText("DXGI device manager failed", hr); return false; }
        attr->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager_);
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        // Lets MF insert a GPU video processor if the decoder can't output our format.
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    } else {
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    hr = g_mf.CreateSourceReaderFromURL(path.c_str(), attr.Get(), &reader_);
    if (FAILED(hr)) {
        *error = hr == MF_E_UNSUPPORTED_BYTESTREAM_TYPE || hr == MF_E_TOPO_CODEC_NOT_FOUND
                     ? HrText("Unsupported video format (for WebM/VP9 install 'VP9 Video Extensions')", hr)
                     : HrText("Cannot open video file", hr);
        return false;
    }
    // Video only: never decode audio.
    reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

    if (!ConfigureOutput()) { *error = DiagnoseCodec(); return false; }

    // Duration (for the selftest / UI only; looping uses actual timestamps).
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                                    MF_PD_DURATION, &var)) && var.vt == VT_UI8) {
        duration_ = static_cast<double>(var.uhVal.QuadPart) / 1e7;
    }
    PropVariantClear(&var);

    // Decode the first frame now so a broken hardware path is detected here.
    bool eos = false;
    if (!ReadOne(eos) || !haveFrame_) {
        *error = error_.empty() ? std::string("Could not decode the first video frame.") : error_;
        return false;
    }
    mediaTime_ = framePts_ > 0 ? framePts_ : 0.0;
    return true;
}

bool VideoSource::ConfigureOutput() {
    // NV12 straight from the decoder is the cheapest path; it needs NV12
    // shader sampling (Windows 8+ / FL 11 hardware). Otherwise ask for RGB32.
    auto canSample = [this](DXGI_FORMAT f) {
        UINT support = 0;
        return hardware_ && SUCCEEDED(device_->CheckFormatSupport(f, &support)) &&
               (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) && (support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE);
    };
    // Planar YUV straight from the GPU decoder is the cheapest path: NV12 for
    // 8-bit video, P010 for 10-bit (e.g. HEVC Main10) when the decoder won't
    // down-convert. RGB32 (converted by MF) is the last resort.
    GUID candidates[3];
    int count = 0;
    if (canSample(DXGI_FORMAT_NV12)) candidates[count++] = MFVideoFormat_NV12;
    if (canSample(DXGI_FORMAT_P010)) candidates[count++] = MFVideoFormat_P010;
    candidates[count++] = MFVideoFormat_RGB32;
    const DWORD stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    for (int i = 0; i < count; ++i) {
        ComPtr<IMFMediaType> type;
        if (FAILED(g_mf.CreateMediaType(type.Put()))) return false;
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, candidates[i]);
        if (SUCCEEDED(reader_->SetCurrentMediaType(stream, nullptr, type.Get()))) {
            nv12_ = !IsEqualGUID(candidates[i], MFVideoFormat_RGB32);   // planar YUV on the GPU
            ComPtr<IMFMediaType> actual;
            if (FAILED(reader_->GetCurrentMediaType(stream, actual.Put()))) return false;
            UINT64 size = 0, rate = 0;
            actual->GetUINT64(MF_MT_FRAME_SIZE, &size);
            width_ = static_cast<UINT>(size >> 32);
            height_ = static_cast<UINT>(size & 0xffffffff);
            // FRAME_SIZE can be the padded coded size (e.g. 1088 for 1080p);
            // the display aperture is the real picture.
            MFVideoArea area{};
            if (SUCCEEDED(actual->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr)) ||
                SUCCEEDED(actual->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr))) {
                if (area.Area.cx > 0 && area.Area.cy > 0 && static_cast<UINT>(area.Area.cx) <= width_ &&
                    static_cast<UINT>(area.Area.cy) <= height_) {
                    width_ = static_cast<UINT>(area.Area.cx);
                    height_ = static_cast<UINT>(area.Area.cy);
                }
            }
            if (SUCCEEDED(actual->GetUINT64(MF_MT_FRAME_RATE, &rate)) && (rate & 0xffffffff)) {
                fps_ = static_cast<double>(rate >> 32) / static_cast<double>(rate & 0xffffffff);
                if (fps_ > 0.0) frameDur_ = 1.0 / fps_;
            }
            ComputeColorMatrix(MFGetAttributeUINT32(actual.Get(), MF_MT_YUV_MATRIX, 0),
                               MFGetAttributeUINT32(actual.Get(), MF_MT_VIDEO_NOMINAL_RANGE, 0));
            return width_ > 0 && height_ > 0;
        }
    }
    return false;
}

std::string VideoSource::DiagnoseCodec() const {
    // Explain *why* nothing could be decoded: almost always a codec whose
    // decoder isn't installed (Windows ships HEVC/VP9/AV1 decoders via the Store).
    ComPtr<IMFMediaType> native;
    GUID sub{};
    if (!reader_ || FAILED(reader_->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                                       native.Put())) ||
        FAILED(native->GetGUID(MF_MT_SUBTYPE, &sub))) {
        return "No usable video output format.";
    }
    const char* codec = "this codec";
    const char* store = nullptr;
    if (IsEqualGUID(sub, MFVideoFormat_HEVC) || IsEqualGUID(sub, MFVideoFormat_HEVC_ES)) {
        codec = "HEVC (H.265)"; store = "HEVC Video Extensions";
    } else if (IsEqualGUID(sub, MFVideoFormat_VP90)) {
        codec = "VP9"; store = "VP9 Video Extensions";
    } else if (IsEqualGUID(sub, MFVideoFormat_AV1)) {
        codec = "AV1"; store = "AV1 Video Extension";
    } else if (IsEqualGUID(sub, MFVideoFormat_H264)) {
        codec = "H.264";
    }
    // Is any decoder for it registered at all?
    bool haveDecoder = true;
    if (g_mf.TEnumEx) {
        MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, sub};
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        if (SUCCEEDED(g_mf.TEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                                       MFT_ENUM_FLAG_SORTANDFILTER,
                                   &in, nullptr, &acts, &n))) {
            for (UINT32 i = 0; i < n; ++i) acts[i]->Release();
            CoTaskMemFree(acts);
            haveDecoder = n > 0;
        }
    }
    char buf[400];
    if (!haveDecoder && store) {
        snprintf(buf, sizeof(buf),
                 "This video uses %s, and Windows has no decoder for it installed.\n\n"
                 "Install \"%s\" from the Microsoft Store, or convert the video to H.264 MP4.", codec, store);
    } else if (!haveDecoder) {
        snprintf(buf, sizeof(buf), "This video uses %s, and Windows has no decoder for it installed. "
                 "Convert it to H.264 MP4.", codec);
    } else {
        snprintf(buf, sizeof(buf), "The %s decoder could not produce a format Mesa can display "
                 "(NV12, P010 or RGB32).", codec);
    }
    return buf;
}

void VideoSource::ComputeColorMatrix(UINT32 matrix, UINT32 range) {
    // BT.709 for HD unless the stream says otherwise; BT.601 for SD.
    bool bt709 = matrix == MFVideoTransferMatrix_BT709 || (matrix == 0 && height_ >= 720);
    if (matrix == MFVideoTransferMatrix_BT601 || matrix == MFVideoTransferMatrix_SMPTE240M) bt709 = false;
    const bool full = range == MFNominalRange_0_255;
    const float ys = full ? 1.0f : 255.0f / 219.0f, yo = full ? 0.0f : 16.0f / 255.0f;
    const float cs = full ? 1.0f : 255.0f / 224.0f, co = 128.0f / 255.0f;
    const float rCr = bt709 ? 1.5748f : 1.402f;
    const float gCb = bt709 ? -0.1873f : -0.344136f, gCr = bt709 ? -0.4681f : -0.714136f;
    const float bCb = bt709 ? 1.8556f : 1.772f;
    // rgb = M * (Y, Cb, Cr, 1)
    const float rows[3][4] = {
        {ys, 0.0f, rCr * cs, -ys * yo - rCr * cs * co},
        {ys, gCb * cs, gCr * cs, -ys * yo - (gCb + gCr) * cs * co},
        {ys, bCb * cs, 0.0f, -ys * yo - bCb * cs * co},
    };
    memcpy(yuvRows_, rows, sizeof(rows));
}

bool VideoSource::EnsureFrameTexture(UINT w, UINT h, DXGI_FORMAT fmt) {
    if (frameTex_ && texW_ == w && texH_ == h && texFmt_ == fmt) return true;
    frameTex_.Reset(); srv0_.Reset(); srv1_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, frameTex_.Put()))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (fmt == DXGI_FORMAT_NV12 || fmt == DXGI_FORMAT_P010 || fmt == DXGI_FORMAT_P016) {
        // 4:2:0 planar: a luma view and an interleaved chroma view. For 10/16-bit
        // (P010/P016) the 16-bit views normalize to the same 0..1 range, so the
        // NV12 shader and colour matrix work unchanged.
        const bool wide = fmt != DXGI_FORMAT_NV12;
        sd.Format = wide ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        if (FAILED(device_->CreateShaderResourceView(frameTex_.Get(), &sd, srv0_.Put()))) return false;
        sd.Format = wide ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(device_->CreateShaderResourceView(frameTex_.Get(), &sd, srv1_.Put()))) return false;
    } else {
        sd.Format = fmt;
        if (FAILED(device_->CreateShaderResourceView(frameTex_.Get(), &sd, srv0_.Put()))) return false;
    }
    texW_ = w; texH_ = h; texFmt_ = fmt;
    return true;
}

bool VideoSource::UploadSample(IMFSample* sample) {
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->GetBufferByIndex(0, buffer.Put()))) return false;

    ComPtr<IMFDXGIBuffer> dxgi;
    if (SUCCEEDED(buffer.As(dxgi))) {
        // GPU path: copy the decoder's (array) texture slice into our texture.
        ComPtr<ID3D11Texture2D> src;
        UINT sub = 0;
        if (FAILED(dxgi->GetResource(__uuidof(ID3D11Texture2D), src.PutVoid())) ||
            FAILED(dxgi->GetSubresourceIndex(&sub))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC sd;
        src->GetDesc(&sd);
        if (!EnsureFrameTexture(sd.Width, sd.Height, sd.Format)) {
            char buf[96];
            snprintf(buf, sizeof(buf), "Unsupported decoder output (DXGI format %d, %ux%u).",
                     static_cast<int>(sd.Format), sd.Width, sd.Height);
            error_ = buf;
            return false;
        }
        ctx_->CopySubresourceRegion(frameTex_.Get(), 0, 0, 0, 0, src.Get(), sub, nullptr);
        // Hold the surface until the next frame so the decoder can't recycle it
        // before the GPU has executed the copy.
        sample->AddRef();
        SafeRelease(heldSample_);
        heldSample_ = sample;
        return true;
    }

    // Software path: RGB32 in system memory.
    if (nv12_) return false;
    hardware_ = false;
    if (!EnsureFrameTexture(width_, height_, DXGI_FORMAT_B8G8R8X8_UNORM)) return false;
    ComPtr<IMF2DBuffer> buf2d;
    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    if (SUCCEEDED(buffer.As(buf2d)) && SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
        if (pitch > 0) {
            ctx_->UpdateSubresource(frameTex_.Get(), 0, nullptr, scan0, static_cast<UINT>(pitch), 0);
        } else {
            // Bottom-up image: repack rows top-down.
            std::vector<BYTE> tmp(static_cast<size_t>(width_) * height_ * 4);
            for (UINT y = 0; y < height_; ++y) {
                memcpy(&tmp[static_cast<size_t>(y) * width_ * 4], scan0 + static_cast<ptrdiff_t>(y) * pitch, width_ * 4);
            }
            ctx_->UpdateSubresource(frameTex_.Get(), 0, nullptr, tmp.data(), width_ * 4, 0);
        }
        buf2d->Unlock2D();
        return true;
    }
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(buffer->Lock(&data, nullptr, &len))) return false;
    bool ok = len >= width_ * height_ * 4;
    if (ok) ctx_->UpdateSubresource(frameTex_.Get(), 0, nullptr, data, width_ * 4, 0);
    buffer->Unlock();
    return ok;
}

bool VideoSource::ReadOne(bool& endOfStream) {
    endOfStream = false;
    for (int guard = 0; guard < 64; ++guard) {
        DWORD streamIndex = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                         &streamIndex, &flags, &ts, sample.Put());
        if (FAILED(hr)) { error_ = HrText("ReadSample failed", hr); return false; }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            if (!ConfigureOutput()) { error_ = "Video format changed to an unsupported type."; return false; }
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { endOfStream = true; return true; }
        if (flags & MF_SOURCE_READERF_ERROR) { error_ = "Video stream error."; return false; }
        if (!sample) continue;   // stream tick / gap
        error_.clear();
        if (!UploadSample(sample.Get())) {
            if (error_.empty()) error_ = "Could not upload video frame.";
            return false;
        }
        LONGLONG dur = 0;
        framePts_ = static_cast<double>(ts) / 1e7;
        const double d = SUCCEEDED(sample->GetSampleDuration(&dur)) && dur > 0 ? static_cast<double>(dur) / 1e7 : frameDur_;
        lastEnd_ = framePts_ + d;
        haveFrame_ = true;
        return true;
    }
    error_ = "Video stream produced no frames.";
    return false;
}

bool VideoSource::Seek(double seconds) {
    if (!reader_) return false;
    PROPVARIANT pos;
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = static_cast<LONGLONG>(seconds * 1e7);
    HRESULT hr = reader_->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);
    if (FAILED(hr)) return false;
    mediaTime_ = seconds;
    framePts_ = -1.0;   // force a decode on the next Advance
    return true;
}

VideoSource::Status VideoSource::Advance(double dt) {
    if (!reader_) return Status::Error;
    mediaTime_ += dt;
    Status result = Status::NoChange;
    // Decode until the current frame covers mediaTime_. Bounded so a stall
    // (e.g. a huge dt) can't block the UI thread for long; we catch up next tick.
    for (int i = 0; i < 8; ++i) {
        if (framePts_ >= 0.0 && mediaTime_ < framePts_ + frameDur_ * 1.01) break;
        bool eos = false;
        if (!ReadOne(eos)) return Status::Error;
        if (eos) {
            // Seamless loop: rewind and wrap the clock by the real stream length.
            const double length = lastEnd_ > 0.0 ? lastEnd_ : (duration_ > 0.0 ? duration_ : 1.0);
            const double t = mediaTime_ - length;
            if (!Seek(0.0)) { error_ = "Seek for loop failed."; return Status::Error; }
            mediaTime_ = t > 0.0 && t < length ? t : 0.0;
            result = Status::Looped;
            continue;
        }
        if (result == Status::NoChange) result = Status::NewFrame;
    }
    return result;
}

bool VideoSource::CurrentFrame(VideoFrameView& v) const {
    if (!haveFrame_ || !srv0_) return false;
    v.srv0 = srv0_.Get();
    v.srv1 = srv1_.Get();
    v.width = width_;
    v.height = height_;
    v.nv12 = texFmt_ == DXGI_FORMAT_NV12 || texFmt_ == DXGI_FORMAT_P010 || texFmt_ == DXGI_FORMAT_P016;
    // Decoder surfaces are often padded (e.g. 1088 rows for 1080p): sample only the picture.
    v.uvMax[0] = texW_ ? static_cast<float>(width_) / static_cast<float>(texW_) : 1.0f;
    v.uvMax[1] = texH_ ? static_cast<float>(height_) / static_cast<float>(texH_) : 1.0f;
    memcpy(v.yuvRows, yuvRows_, sizeof(yuvRows_));
    return true;
}

void VideoSource::Close() {
    srv0_.Reset(); srv1_.Reset(); frameTex_.Reset();
    SafeRelease(heldSample_);
    SafeRelease(reader_);
    SafeRelease(manager_);
    ctx_.Reset();
    device_.Reset();
    haveFrame_ = false;
    framePts_ = -1.0;
    texW_ = texH_ = 0;
    if (mfStarted_) { MfStop(); mfStarted_ = false; }   // tears down MF work queues / decoder threads
}

}  // namespace mesa
