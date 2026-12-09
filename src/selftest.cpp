// LiteWall - headless self test (--selftest <dir>): compiles and renders every
// built-in shader offscreen (and optionally a video), writes BMPs + a report.
// Used by CI on GitHub's Windows runners; also handy for checking a new shader.
#include "selftest.h"

#include "builtin_shaders.h"
#include "renderer.h"
#include "shaders.h"
#ifdef LITEWALL_VIDEO
#include "video.h"
#endif

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace lw {

namespace {

bool WriteBmp(const std::wstring& path, const std::vector<uint8_t>& bgra, UINT w, UINT h) {
    const UINT rowBytes = (w * 3 + 3) & ~3u;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + rowBytes * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = static_cast<LONG>(w);
    ih.biHeight = static_cast<LONG>(h);   // bottom-up
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biSizeImage = rowBytes * h;
    std::vector<uint8_t> data(static_cast<size_t>(rowBytes) * h);
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* src = &bgra[static_cast<size_t>(h - 1 - y) * w * 4];
        uint8_t* dst = &data[static_cast<size_t>(y) * rowBytes];
        for (UINT x = 0; x < w; ++x) { dst[x * 3] = src[x * 4]; dst[x * 3 + 1] = src[x * 4 + 1]; dst[x * 3 + 2] = src[x * 4 + 2]; }
    }
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = WriteFile(f, &fh, sizeof(fh), &n, nullptr) && WriteFile(f, &ih, sizeof(ih), &n, nullptr) &&
              WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &n, nullptr);
    CloseHandle(f);
    return ok != FALSE;
}

// Mean absolute deviation of luma: ~0 for a blank/uniform image.
double ImageVariation(const std::vector<uint8_t>& bgra) {
    const size_t n = bgra.size() / 4;
    if (!n) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += bgra[i * 4 + 1];
    const double mean = sum / static_cast<double>(n);
    double dev = 0.0;
    for (size_t i = 0; i < n; ++i) dev += (bgra[i * 4 + 1] > mean) ? bgra[i * 4 + 1] - mean : mean - bgra[i * 4 + 1];
    return dev / static_cast<double>(n);
}

class Report {
public:
    explicit Report(const std::wstring& path) {
        file_ = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~Report() { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }
    void Line(const char* fmt, ...) {
        char buf[2048];
        va_list a;
        va_start(a, fmt);
        int n = vsnprintf(buf, sizeof(buf) - 2, fmt, a);
        va_end(a);
        if (n < 0) return;
        if (n > static_cast<int>(sizeof(buf)) - 2) n = static_cast<int>(sizeof(buf)) - 2;
        buf[n++] = '\n';
        DWORD w = 0;
        if (file_ != INVALID_HANDLE_VALUE) WriteFile(file_, buf, static_cast<DWORD>(n), &w, nullptr);
    }
private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
};

std::string Narrow(const wchar_t* w) {
    char buf[512] = {};
    WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
    return buf;
}

}  // namespace

int RunSelfTest(const std::wstring& outDir, const std::wstring& videoPath) {
    CreateDirectoryW(outDir.c_str(), nullptr);
    Report rep(outDir + L"\\selftest.txt");
    int failures = 0;

    Renderer r;
    if (!r.CreateDevice()) { rep.Line("FAIL device creation"); return 1; }
    rep.Line("adapter: %s", Narrow(r.AdapterName()).c_str());

    const UINT W = 640, H = 360;
    for (int i = 0; i < kBuiltinShaderCount; ++i) {
        const BuiltinShader& s = kBuiltinShaders[i];
        std::string err;
        double t0 = NowSeconds();
        if (!r.SetWallpaperShader(BuildWallpaperShader(s.source, ShaderLanguage::Hlsl), &err)) {
            rep.Line("FAIL shader %s: %s", s.file, err.c_str());
            ++failures;
            continue;
        }
        double compileMs = (NowSeconds() - t0) * 1000.0;
        RenderTarget t;
        ComPtr<ID3D11Texture2D> tex;
        if (!r.CreateOffscreenTarget(t, W, H, tex)) { rep.Line("FAIL offscreen target"); return 1; }
        r.DrawShader(t, 12.5f, 1.0f / 30.0f, 375.0f);
        std::vector<uint8_t> px;
        UINT w = 0, h = 0;
        if (!r.Readback(tex.Get(), px, w, h)) { rep.Line("FAIL readback"); ++failures; continue; }
        const double var = ImageVariation(px);
        wchar_t name[128];
        swprintf(name, 128, L"\\shader_%d.bmp", i);
        WriteBmp(outDir + name, px, w, h);
        const bool ok = var > 1.0;   // must produce a non-uniform image
        if (!ok) ++failures;
        rep.Line("%s shader %s compile=%.1fms variation=%.2f", ok ? "PASS" : "FAIL", s.file, compileMs, var);
    }

    // Shadertoy-style GLSL compatibility layer: a small representative shader.
    {
        static const char kGlsl[] =
            "vec3 pal(float t) { return 0.5 + 0.5 * cos(6.28318 * (t + vec3(0.0, 0.33, 0.67))); }\n"
            "void mainImage(out vec4 fragColor, in vec2 fragCoord) {\n"
            "    vec2 uv = fragCoord / iResolution.xy;\n"
            "    float d = length(uv - 0.5);\n"
            "    vec3 col = pal(fract(d * 2.0 - iTime * 0.1)) * mix(1.0, 0.6, uv.y);\n"
            "    col *= smoothstep(0.0, 0.02, abs(mod(d * 10.0, 1.0) - 0.5));\n"
            "    fragColor = vec4(col, 1.0);\n"
            "}\n";
        std::string err;
        bool ok = r.SetWallpaperShader(BuildWallpaperShader(kGlsl, ShaderLanguage::Glsl), &err);
        if (ok) {
            RenderTarget t;
            ComPtr<ID3D11Texture2D> tex;
            std::vector<uint8_t> px;
            UINT w = 0, h = 0;
            ok = r.CreateOffscreenTarget(t, W, H, tex) && r.DrawShader(t, 3.0f, 0.03f, 90.0f) &&
                 r.Readback(tex.Get(), px, w, h) && ImageVariation(px) > 1.0;
            if (ok) WriteBmp(outDir + L"\\glsl_compat.bmp", px, w, h);
        }
        if (!ok) ++failures;
        rep.Line("%s glsl compatibility %s", ok ? "PASS" : "FAIL", err.c_str());
    }

#ifdef LITEWALL_VIDEO
    if (!videoPath.empty()) {
        VideoSource video;
        std::string err;
        if (!video.Open(videoPath, r.Device(), &err)) {
            rep.Line("FAIL video open: %s", err.c_str());
            ++failures;
        } else {
            rep.Line("video: %ux%u %s %.2ffps duration=%.2fs", video.Width(), video.Height(),
                     video.IsNv12() ? "NV12" : "RGB32", video.FrameRate(), video.DurationSeconds());
            // Decode past the end once to exercise the seamless loop.
            const double dur = video.DurationSeconds() > 0 ? video.DurationSeconds() : 2.0;
            int frames = 0, loops = 0;
            double clock = 0.0;
            const double t0 = NowSeconds();
            while (clock < dur * 1.5 + 0.5 && frames < 2000) {
                VideoSource::Status st = video.Advance(1.0 / 30.0);
                if (st == VideoSource::Status::Looped) ++loops;
                if (st == VideoSource::Status::Error) { rep.Line("FAIL video decode: %s", video.LastError().c_str()); ++failures; break; }
                clock += 1.0 / 30.0;
                ++frames;
            }
            const double ms = (NowSeconds() - t0) * 1000.0;
            RenderTarget t;
            ComPtr<ID3D11Texture2D> tex;
            std::vector<uint8_t> px;
            UINT w = 0, h = 0;
            VideoFrameView view;
            bool ok = video.CurrentFrame(view) && r.CreateOffscreenTarget(t, W, H, tex) &&
                      r.DrawVideo(t, view, VideoFit::Cover) && r.Readback(tex.Get(), px, w, h);
            const double var = ok ? ImageVariation(px) : 0.0;
            if (ok) WriteBmp(outDir + L"\\video.bmp", px, w, h);
            ok = ok && var > 1.0 && loops >= 1;
            if (!ok) ++failures;
            rep.Line("%s video decode frames=%d loops=%d time=%.0fms variation=%.2f hw=%d texture_format=%d", ok ? "PASS" : "FAIL",
                     frames, loops, ms, var, video.UsesHardwareDecoder() ? 1 : 0, video.TextureFormat());
        }
    }

#else
    if (!videoPath.empty()) rep.Line("SKIP video (built without video support)");
#endif

    rep.Line("%s (%d failure%s)", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 2 : 0;
}

}  // namespace lw
