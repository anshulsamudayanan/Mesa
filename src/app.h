// LiteWall - application core: message loop, frame pacing, wallpaper windows.
#pragma once

#include "common.h"
#include "desktop.h"
#include "renderer.h"
#include "settings.h"

#include <string>
#include <vector>

namespace lw {

struct Options {
    bool windowed = false;          // --window: render into a normal window (debug)
    double exitAfterSeconds = 0.0;  // --exit-after N: quit automatically (testing)
    std::wstring shaderOverride;    // --shader <file>
    std::wstring videoOverride;     // --video <file>
    int fpsOverride = 0;            // --fps N
    int builtinOverride = -1;       // --builtin N
    std::wstring reportPath;        // --report <file>: write run statistics on exit
};

class App {
public:
    int Run(HINSTANCE inst, const Options& opt);

private:
    static LRESULT CALLBACK ControlWndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK WallpaperWndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT HandleControlMessage(HWND, UINT, WPARAM, LPARAM);

    bool RegisterClasses();
    bool CreateTargets();          // attach to desktop + one window/swap chain per monitor
    void DestroyTargets();
    bool CreateGpuResources();     // device + swap chains + current source
    void ReleaseGpuResources();
    bool LoadSource();             // compile shader / open video for current settings
    void RebuildAll();             // after display / shell / device changes

    void WriteReport() const;
    void RenderFrame();
    void ScheduleNextFrame(bool restart);
    void UpdateActiveState();      // start/stop the frame timer based on pause state
    bool AnyTargetVisible() const;

    HINSTANCE inst_ = nullptr;
    Options opt_;
    Settings settings_;
    HWND control_ = nullptr;       // hidden message-only window
    DesktopHost host_;
    Renderer renderer_;
    std::vector<RenderTarget> targets_;

    HANDLE timer_ = nullptr;
    bool rendering_ = false;       // frame timer armed
    bool running_ = true;
    double frameInterval_ = 1.0 / 30.0;
    double nextFrameTime_ = 0.0;
    double lastFrameTime_ = 0.0;
    double animTime_ = 0.0;        // shader time: advances only while rendering
    double frameCount_ = 0.0;
    double startTime_ = 0.0;
    unsigned long long framesPresented_ = 0;
    bool sourceError_ = false;     // last LoadSource failed; draw black instead
    std::string lastError_;
};

}  // namespace lw
