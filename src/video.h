// Mesa - looping video playback through Media Foundation.
//
// The source reader decodes on the GPU (DXVA via a DXGI device manager bound
// to our D3D11 device), and frames stay on the GPU: each decoded NV12 texture
// is copied into one shader-readable texture and converted to RGB in a pixel
// shader. If hardware decoding is unavailable we fall back to MF's software
// decoder with RGB32 output uploaded to the same texture.
//
// mfplat/mfreadwrite are loaded on first use, and MFShutdown is called when
// the video is closed, so a shader-only session never pays for Media Foundation.
#pragma once

#include "common.h"
#include "renderer.h"

#include <d3d11.h>
#include <string>

struct IMFSourceReader;
struct IMFDXGIDeviceManager;
struct IMFSample;

namespace mesa {

class VideoSource {
public:
    enum class Status { NoChange, NewFrame, Looped, Error };

    ~VideoSource() { Close(); }

    // allowHardware=false forces MF's software decoder (fallback after a
    // hardware decode failure).
    bool Open(const std::wstring& path, ID3D11Device* device, std::string* error, bool allowHardware = true);
    void Close();
    bool IsOpen() const { return reader_ != nullptr; }

    // Advances media time by `dt` seconds and decodes the frame due at that
    // time (decoding no frames if the current one is still valid). Loops at
    // the end of the stream.
    Status Advance(double dt);
    bool CurrentFrame(VideoFrameView& view) const;

    double Position() const { return mediaTime_; }
    bool Seek(double seconds);

    UINT Width() const { return width_; }
    UINT Height() const { return height_; }
    bool IsNv12() const { return nv12_; }
    double FrameRate() const { return fps_; }
    double DurationSeconds() const { return duration_; }
    bool UsesHardwareDecoder() const { return hardware_; }
    // Format of the decoded frame texture (DXGI_FORMAT number), for diagnostics.
    int TextureFormat() const { return static_cast<int>(texFmt_); }
    const std::string& LastError() const { return error_; }

private:
    bool OpenReader(const std::wstring& path, bool hardware, std::string* error);
    bool ConfigureOutput();
    std::string DiagnoseCodec() const;   // human-readable reason when nothing decodes
    bool ReadOne(bool& endOfStream);      // decode one sample into frameTex_
    bool UploadSample(IMFSample* sample);
    bool EnsureFrameTexture(UINT w, UINT h, DXGI_FORMAT fmt);
    void ComputeColorMatrix(UINT32 matrix, UINT32 range);

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    IMFDXGIDeviceManager* manager_ = nullptr;
    IMFSourceReader* reader_ = nullptr;
    ComPtr<ID3D11Texture2D> frameTex_;
    ComPtr<ID3D11ShaderResourceView> srv0_, srv1_;
    UINT texW_ = 0, texH_ = 0;
    DXGI_FORMAT texFmt_ = DXGI_FORMAT_UNKNOWN;

    UINT width_ = 0, height_ = 0;
    bool nv12_ = true;
    bool hardware_ = false;
    double fps_ = 30.0;
    double duration_ = 0.0;
    float yuvRows_[3][4] = {};

    double mediaTime_ = 0.0;     // playback position (seconds)
    double framePts_ = -1.0;     // timestamp of the frame in frameTex_
    double frameDur_ = 1.0 / 30.0;
    double lastEnd_ = 0.0;       // end time of the last decoded frame (loop length)
    bool haveFrame_ = false;
    bool mfStarted_ = false;
    // The decoder surface behind the current frame, kept alive until the next
    // frame replaces it so the decoder can't reuse it before our GPU copy runs.
    IMFSample* heldSample_ = nullptr;
    std::string error_;
};

}  // namespace mesa
