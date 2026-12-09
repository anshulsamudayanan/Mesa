// LiteWall - persistent settings (%APPDATA%\LiteWall\settings.ini) and autostart.
#pragma once

#include "common.h"
#include "renderer.h"

#include <string>
#include <vector>

namespace lw {

enum class SourceType { Builtin, ShaderFile, Video };

struct Settings {
    SourceType source = SourceType::Builtin;
    int builtinIndex = 0;
    std::wstring path;            // shader or video file for ShaderFile / Video
    int fps = 30;                 // 15, 24, 30 or 60 (any 1..240 accepted from the INI)
    bool paused = false;          // user pause
    bool pauseOnBattery = false;
    bool pauseOnMaximized = true; // per-monitor: pause when a maximized window covers it
    bool pauseOnFullscreen = true;
    float renderScale = 1.0f;     // shader resolution scale (0.25..1), DWM upscales
    int releaseAfterSeconds = 30; // free decoder/GPU memory after this long paused
    VideoFit videoFit = VideoFit::Cover;
    bool ecoQos = true;           // Windows 11 efficiency mode (EcoQoS)
    bool watchdog = true;         // helper process restores the wallpaper if we're killed
    double speed = 1.0;           // animation / playback speed, 0.25..2.00 in 0.25 steps
    // Most recently used wallpapers, newest first (max kMaxRecent). Entries are
    // "builtin:N", "shader:<path>" or "video:<path>".
    std::vector<std::wstring> recent;
    static constexpr size_t kMaxRecent = 5;

    void PushRecent();            // move the current source to the front of `recent`
    static std::wstring EncodeSource(SourceType type, int builtinIndex, const std::wstring& path);
    static bool DecodeSource(const std::wstring& entry, SourceType& type, int& builtinIndex, std::wstring& path);

    void Load();
    void Save() const;
    static std::wstring FilePath();
};

// "Start with Windows" via HKCU\Software\Microsoft\Windows\CurrentVersion\Run.
bool IsAutostartEnabled();
bool SetAutostart(bool enable);

}  // namespace lw
