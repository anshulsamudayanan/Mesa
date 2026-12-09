#include "shaders.h"

#include <d3dcompiler.h>
#include <cstdio>

namespace lw {

namespace {

// Bump when the prelude/epilogue or compile flags change, to invalidate caches.
constexpr char kCacheTag[] = "litewall-shader-v2";

const char kHlslPrelude[] = R"(
cbuffer LiteWallConstants : register(b0)
{
    float  iTime;        // seconds, stops while paused
    float  iTimeDelta;   // seconds since last frame
    float2 iResolution;  // render target size in pixels
    float2 iOffset;      // monitor top-left on the virtual desktop (pixels)
    float  iFrame;       // frame counter
    float  iPad0;
};
#line 1
)";

const char kHlslEpilogue[] = R"(
float4 litewall_ps_main(float4 pos : SV_Position) : SV_Target
{
    float2 fragCoord = float2(pos.x, iResolution.y - pos.y);
    return float4(saturate(mainImage(fragCoord).rgb), 1.0);
}
)";

// Best-effort Shadertoy-style GLSL compatibility layer (see README for limits).
const char kGlslPrelude[] = R"(
cbuffer LiteWallConstants : register(b0)
{
    float  iTime;
    float  iTimeDelta;
    float2 lw_Resolution;
    float2 iOffset;
    float  lw_Frame;
    float  iPad0;
};
#define iResolution float3(lw_Resolution, 1.0)
#define iFrame ((int)lw_Frame)
#define vec2 float2
#define vec3 float3
#define vec4 float4
#define ivec2 int2
#define ivec3 int3
#define ivec4 int4
#define bvec2 bool2
#define bvec3 bool3
#define mat2 float2x2
#define mat3 float3x3
#define mat4 float4x4
#define fract frac
#define mix lerp
#define inversesqrt rsqrt
#define dFdx ddx
#define dFdy ddy
#define mod(x, y) ((x) - (y) * floor((x) / (y)))
#define precision
#define highp
#define mediump
#define lowp
#line 1
)";

const char kGlslEpilogue[] = R"(
float4 litewall_ps_main(float4 pos : SV_Position) : SV_Target
{
    float2 fragCoord = float2(pos.x, lw_Resolution.y - pos.y);
    float4 fragColor = float4(0.0, 0.0, 0.0, 1.0);
    mainImage(fragColor, fragCoord);
    return float4(saturate(fragColor.rgb), 1.0);
}
)";

uint64_t Fnv1a(uint64_t h, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

std::wstring CachePath(const std::string& source, const char* entry, const char* target) {
    uint64_t h = 1469598103934665603ULL;
    h = Fnv1a(h, kCacheTag, sizeof(kCacheTag));
    h = Fnv1a(h, entry, strlen(entry) + 1);
    h = Fnv1a(h, target, strlen(target) + 1);
    h = Fnv1a(h, source.data(), source.size());
    std::wstring dir = AppDataDirectory() + L"\\cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t name[32];
    swprintf(name, 32, L"\\%016llx.cso", static_cast<unsigned long long>(h));
    return dir + name;
}

bool ReadBinaryFile(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (64 << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        ok = ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &read, nullptr) &&
             read == out.size();
    }
    CloseHandle(f);
    return ok;
}

void WriteBinaryFile(const std::wstring& path, const void* data, size_t len) {
    // Write to a temp file then rename, so a crash never leaves a torn cache entry.
    std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    BOOL ok = WriteFile(f, data, static_cast<DWORD>(len), &written, nullptr);
    CloseHandle(f);
    if (ok && written == len) MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    else DeleteFileW(tmp.c_str());
}

HMODULE g_compiler = nullptr;
pD3DCompile g_d3dCompile = nullptr;

bool LoadCompiler() {
    if (g_d3dCompile) return true;
    // d3dcompiler_47.dll ships with Windows 10/11 in System32.
    g_compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g_compiler) g_compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!g_compiler) return false;
    g_d3dCompile = reinterpret_cast<pD3DCompile>(
        reinterpret_cast<void*>(GetProcAddress(g_compiler, "D3DCompile")));
    if (!g_d3dCompile) { FreeLibrary(g_compiler); g_compiler = nullptr; }
    return g_d3dCompile != nullptr;
}

}  // namespace

const char kFullscreenVS[] = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
cbuffer VideoConstants : register(b1)
{
    float4 uvRect;   // xy = scale, zw = offset (for cover/contain fitting)
};
VSOut vs_main(uint id : SV_VertexID)
{
    // One oversized triangle covering the whole viewport (no vertex buffer).
    VSOut o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.pos = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = t * uvRect.xy + uvRect.zw;
    return o;
}
)";

const char kVideoPS[] = R"(
Texture2D<float>  texY  : register(t0);
Texture2D<float2> texUV : register(t1);
Texture2D<float4> texRGB : register(t0);
SamplerState samp : register(s0);
cbuffer VideoConstants : register(b1)
{
    float4 uvRect;
    float4 yuvRow0;   // limited/full-range YUV -> RGB matrix rows (w = offset)
    float4 yuvRow1;
    float4 yuvRow2;
    float4 uvLimit;   // xy = largest valid uv (decoder textures may be padded)
};
float4 ps_nv12(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    if (any(uv < 0.0) || any(uv > uvLimit.xy)) return float4(0.0, 0.0, 0.0, 1.0);
    float3 yuv = float3(texY.Sample(samp, uv), texUV.Sample(samp, uv));
    float4 v = float4(yuv, 1.0);
    return float4(saturate(float3(dot(yuvRow0, v), dot(yuvRow1, v), dot(yuvRow2, v))), 1.0);
}
float4 ps_rgb(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    if (any(uv < 0.0) || any(uv > uvLimit.xy)) return float4(0.0, 0.0, 0.0, 1.0);
    return float4(texRGB.Sample(samp, uv).rgb, 1.0);
}
)";

std::string BuildWallpaperShader(const std::string& body, ShaderLanguage lang) {
    std::string s;
    s.reserve(body.size() + 2048);
    if (lang == ShaderLanguage::Glsl) {
        s += kGlslPrelude; s += body; s += "\n"; s += kGlslEpilogue;
    } else {
        s += kHlslPrelude; s += body; s += "\n"; s += kHlslEpilogue;
    }
    return s;
}

bool CompileShader(const std::string& source, const char* entry, const char* target,
                   std::vector<uint8_t>& bytecode, std::string* errors) {
    std::wstring cache = CachePath(source, entry, target);
    if (ReadBinaryFile(cache, bytecode)) return true;

    if (!LoadCompiler()) {
        if (errors) *errors = "d3dcompiler_47.dll could not be loaded.";
        return false;
    }
    ComPtr<ID3DBlob> code, err;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS;
    HRESULT hr = g_d3dCompile(source.data(), source.size(), "wallpaper", nullptr, nullptr, entry,
                              target, flags, 0, code.Put(), err.Put());
    if (FAILED(hr) || !code) {
        if (errors) {
            *errors = err ? std::string(static_cast<const char*>(err->GetBufferPointer()),
                                        err->GetBufferSize())
                          : std::string("Shader compilation failed.");
        }
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    bytecode.assign(p, p + code->GetBufferSize());
    WriteBinaryFile(cache, bytecode.data(), bytecode.size());
    return true;
}

void UnloadShaderCompiler() {
    if (g_compiler) {
        FreeLibrary(g_compiler);
        g_compiler = nullptr;
        g_d3dCompile = nullptr;
    }
}

bool ReadTextFile(const std::wstring& path, std::string& out) {
    std::vector<uint8_t> bytes;
    if (!ReadBinaryFile(path, bytes)) return false;
    size_t start = 0;
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) start = 3;
    out.assign(reinterpret_cast<const char*>(bytes.data()) + start, bytes.size() - start);
    return true;
}

}  // namespace lw
