// LiteWall - persistent settings (%APPDATA%\LiteWall\settings.ini) and autostart.
#pragma once

#include "common.h"
#include "renderer.h"

#include <string>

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

    void Load();
    void Save() const;
    static std::wstring FilePath();
};

// "Start with Windows" via HKCU\Software\Microsoft\Windows\CurrentVersion\Run.
bool IsAutostartEnabled();
bool SetAutostart(bool enable);

}  // namespace lw
