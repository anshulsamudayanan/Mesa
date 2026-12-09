// LiteWall - application core: message loop, frame pacing, wallpaper windows.
#pragma once

#include "common.h"
#include "desktop.h"
#include "pause_monitor.h"
#include "renderer.h"
#include "settings.h"
#include "tray.h"
#include "video.h"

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
    int swapOverride = 0;           // --swap flip|bitblt (debug): 1 flip, 2 bit-blt
    bool noLayered = false;         // --no-layered (debug): plain child in 24H2 mode
};

enum class PauseReason { None, User, Battery, Locked, DisplayOff, Suspended, Fullscreen, Occluded, NoDevice };
const wchar_t* PauseReasonText(PauseReason r);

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
    void UpdateFrameInterval();
    void UpdateTooltip();
    void ReportSourceError();
    void OnTrayCommand(UINT cmd);
    bool SwitchSource(SourceType type, int builtinIndex, const std::wstring& path);
    std::wstring SourceDisplayName() const;
    void ScheduleNextFrame(bool restart);
    void EvaluatePause();          // recompute occlusion + global state, then UpdateActiveState
    void UpdateActiveState();      // start/stop the frame timer based on pause state
    bool AnyTargetVisible() const;
    PauseReason CurrentPauseReason() const;
    void ReleaseForLongPause();    // free GPU / decoder memory after a long pause
    void RestoreAfterRelease();

    HINSTANCE inst_ = nullptr;
    Options opt_;
    Settings settings_;
    HWND control_ = nullptr;       // hidden message-only window
    DesktopHost host_;
    Renderer renderer_;
    std::vector<RenderTarget> targets_;
    PauseMonitor pause_;
    Tray tray_;
    VideoSource video_;
    bool videoClosedForPause_ = false;  // decoder freed during a long, visible pause
    double videoResumePos_ = -1.0;      // seek here when the video is reopened
    bool forceRedraw_ = true;           // present even if the video frame didn't change
    bool gpuReleased_ = false;     // device + swap chains freed, windows hidden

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
