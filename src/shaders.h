// LiteWall - HLSL source assembly and on-demand compilation with a disk cache.
#pragma once

#include "common.h"

#include <string>
#include <vector>

namespace lw {

enum class ShaderLanguage { Hlsl, Glsl };

// Wraps a user/built-in wallpaper shader (which defines mainImage) with the
// LiteWall prelude (constant buffer) and the real pixel-shader entry point.
std::string BuildWallpaperShader(const std::string& body, ShaderLanguage lang);

// Internal shaders.
extern const char kFullscreenVS[];   // entry: vs_main
extern const char kVideoPS[];        // entries: ps_nv12, ps_rgb

// Compiles HLSL to DXBC. Results are cached in %APPDATA%\LiteWall\cache so the
// compiler DLL is normally never loaded after the first run.
bool CompileShader(const std::string& source, const char* entry, const char* target,
                   std::vector<uint8_t>& bytecode, std::string* errors);

// Frees d3dcompiler_47.dll if it was loaded (call after a batch of compiles).
void UnloadShaderCompiler();

// Reads a whole file (UTF-8 / ANSI text) into a string.
bool ReadTextFile(const std::wstring& path, std::string& out);

}  // namespace lw
