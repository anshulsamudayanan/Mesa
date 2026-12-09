#include "app.h"

#include "builtin_shaders.h"
#include "shaders.h"

#include <psapi.h>
#include <shellapi.h>
#include <cstdio>
#include <cstring>

namespace lw {

namespace {

constexpr wchar_t kControlClass[] = L"LiteWallControl";
constexpr wchar_t kWallpaperClass[] = L"LiteWallWallpaper";
constexpr UINT_PTR kTimerExitAfter = 1;
constexpr UINT_PTR kTimerRebuild = 2;
constexpr UINT_PTR kTimerRelease = 3;
constexpr UINT_PTR kTimerFlyoutMark = 4;    // --flyout-test timeline
constexpr UINT_PTR kTimerFlyoutOpen = 5;
constexpr UINT_PTR kTimerFlyoutClose = 6;
constexpr UINT_PTR kTimerFlyoutAfter = 7;

UINT g_taskbarCreatedMsg = 0;

bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    size_t n = wcslen(suffix);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

bool IsShaderPath(const std::wstring& p) {
    return EndsWithI(p, L".hlsl") || EndsWithI(p, L".glsl") || EndsWithI(p, L".frag");
}

std::wstring DisplayNameFor(SourceType type, int builtinIndex, const std::wstring& path) {
    if (type == SourceType::Builtin) {
        const int i = builtinIndex >= 0 && builtinIndex < kBuiltinShaderCount ? builtinIndex : 0;
        return kBuiltinShaders[i].name;
    }
    size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) name.resize(dot);
    return name;
}

unsigned long long Fnv1a(const void* data, size_t n, unsigned long long h = 1469598103934665603ull) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

// PROCESS_MEMORY_COUNTERS_EX2 (Windows 10 1809+), declared here because older
// SDK / MinGW headers lack it. PrivateWorkingSetSize is Task Manager's "Memory".
struct ProcessMemoryCountersEx2 {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivateUsage;
    SIZE_T PrivateWorkingSetSize;
    ULONG64 SharedCommitUsage;
};

}  // namespace

const wchar_t* PauseReasonText(PauseReason r) {
    switch (r) {
        case PauseReason::User: return L"paused";
        case PauseReason::Battery: return L"paused (on battery)";
        case PauseReason::Locked: return L"paused (screen locked)";
        case PauseReason::DisplayOff: return L"paused (display off)";
        case PauseReason::Suspended: return L"paused (sleeping)";
        case PauseReason::Fullscreen: return L"paused (fullscreen app)";
        case PauseReason::Occluded: return L"paused (desktop covered)";
        case PauseReason::NoDevice: return L"error (no Direct3D device)";
        default: return L"running";
    }
}

int App::Run(HINSTANCE inst, const Options& opt) {
    inst_ = inst;
    opt_ = opt;
    settings_.Load();
    if (opt_.fpsOverride > 0) settings_.fps = opt_.fpsOverride;
    if (opt_.builtinOverride >= 0) { settings_.source = SourceType::Builtin; settings_.builtinIndex = opt_.builtinOverride; }
    if (!opt_.shaderOverride.empty()) { settings_.source = SourceType::ShaderFile; settings_.path = opt_.shaderOverride; }
    if (!opt_.videoOverride.empty()) { settings_.source = SourceType::Video; settings_.path = opt_.videoOverride; }
    settings_.PushRecent();
    // Free slots in the wallpaper grid show the built-in shaders.
    for (int i = 0; i < kBuiltinShaderCount && settings_.recent.size() < Settings::kMaxRecent; ++i) {
        const std::wstring e = Settings::EncodeSource(SourceType::Builtin, i, L"");
        bool present = false;
        for (const std::wstring& r : settings_.recent) present = present || r == e;
        if (!present) settings_.recent.push_back(e);
    }
    UpdateFrameInterval();

    if (!RegisterClasses()) return 1;
    // Hidden top-level window (never shown). Not message-only: those don't
    // receive broadcasts such as TaskbarCreated / WM_DISPLAYCHANGE, and can't
    // own a tray menu.
    control_ = CreateWindowExW(WS_EX_TOOLWINDOW, kControlClass, L"LiteWall", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                               inst_, this);
    if (!control_) return 1;
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(control_, g_taskbarCreatedMsg, MSGFLT_ALLOW, nullptr);
    tray_.Create(control_, inst_);

    // High-resolution waitable timer (Win10 1803+) for precise, sleep-based pacing.
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (!timer_) return 1;

    if (!opt_.windowed) RememberOriginalWallpaper();
    startTime_ = NowSeconds();
    if (!CreateGpuResources()) {
        MessageBoxW(nullptr, L"LiteWall could not initialize Direct3D 11 or attach to the desktop.",
                    L"LiteWall", MB_ICONERROR);
    }
    pause_.Start(control_);
    if (opt_.exitAfterSeconds > 0) {
        SetTimer(control_, kTimerExitAfter, static_cast<UINT>(opt_.exitAfterSeconds * 1000.0), nullptr);
    }
    EvaluatePause();
    if (opt_.flyoutTest) {
        SetTimer(control_, kTimerFlyoutMark, 2000, nullptr);
        SetTimer(control_, kTimerFlyoutOpen, 5000, nullptr);
    }

    // Main loop: sleep in the kernel until either a window message arrives or
    // the frame timer fires. When nothing animates the timer isn't waited on,
    // so the process uses no CPU at all.
    while (running_) {
        HANDLE handles[1] = {timer_};
        DWORD count = rendering_ ? 1 : 0;
        DWORD r = MsgWaitForMultipleObjectsEx(count, handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (count && r == WAIT_OBJECT_0) {
            RenderFrame();
            ScheduleNextFrame(false);
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { running_ = false; break; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CancelWaitableTimer(timer_);
    if (flyout_.Window()) DestroyWindow(flyout_.Window());
    pause_.Stop();
    tray_.Destroy();
    if (!opt_.reportPath.empty()) WriteReport();
    ReleaseGpuResources();
    DestroyTargets();
    if (!opt_.windowed) RestoreOriginalWallpaper();
    CloseHandle(timer_);
    DestroyWindow(control_);
    return 0;
}

bool App::RegisterClasses() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ControlWndProc;
    wc.hInstance = inst_;
    wc.lpszClassName = kControlClass;
    if (!RegisterClassExW(&wc)) return false;

    WNDCLASSEXW ww{};
    ww.cbSize = sizeof(ww);
    ww.lpfnWndProc = WallpaperWndProc;
    ww.hInstance = inst_;
    ww.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    ww.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    ww.lpszClassName = kWallpaperClass;
    return RegisterClassExW(&ww) != 0;
}

LRESULT CALLBACK App::ControlWndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(wnd, GWLP_USERDATA));
    return self ? self->HandleControlMessage(wnd, msg, wp, lp) : DefWindowProcW(wnd, msg, wp, lp);
}

LRESULT CALLBACK App::WallpaperWndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: return 1;               // D3D owns the pixels
        case WM_NCHITTEST: return HTTRANSPARENT;    // clicks go to the desktop
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_CLOSE:
            // Debug window: closing it quits the app.
            PostQuitMessage(0);
            return 0;
        default: return DefWindowProcW(wnd, msg, wp, lp);
    }
}

LRESULT App::HandleControlMessage(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (pause_.HandleMessage(msg, wp, lp)) {
        EvaluatePause();
        return msg == WM_POWERBROADCAST ? TRUE : 0;
    }
    if (g_taskbarCreatedMsg && msg == g_taskbarCreatedMsg) {
        // Explorer restarted: the WorkerW/Progman we were attached to is gone.
        Log(L"TaskbarCreated: re-attaching");
        tray_.Recreate();
        SetTimer(wnd, kTimerRebuild, 1500, nullptr);
        return 0;
    }
    switch (msg) {
        case WM_APP_TRAY:
            switch (LOWORD(lp)) {
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    ToggleFlyout();
                    break;
                case WM_CONTEXTMENU: {
                    if (flyout_.IsOpen()) flyout_.Close();
                    const UINT cmd = tray_.ShowMiniMenu();
                    if (cmd == kCmdOpenFlyout) {
                        if (!flyout_.IsOpen()) flyout_.Open(inst_, tray_.IconRect(), opt_.flyoutTest);
                    } else {
                        OnTrayCommand(cmd);
                    }
                    break;
                }
                default: break;
            }
            return 0;
        case WM_TIMER:
            if (wp == kTimerExitAfter) { KillTimer(wnd, wp); PostQuitMessage(0); }
            else if (wp == kTimerRebuild) { KillTimer(wnd, wp); RebuildAll(); }
            else if (wp == kTimerRelease) { KillTimer(wnd, wp); if (!rendering_) ReleaseForLongPause(); }
            else if (wp >= kTimerFlyoutMark && wp <= kTimerFlyoutAfter) {
                // --flyout-test: CPU % (of all cores) and memory over three windows:
                // 2-5 s before opening, 5-11 s open, 11-17 s after closing.
                KillTimer(wnd, wp);
                SYSTEM_INFO si;
                GetSystemInfo(&si);
                const double now = NowSeconds(), cpu = ProcessCpuSeconds();
                const double pct = now > testMark_ ? (cpu - testMarkCpu_) / (now - testMark_) * 100.0 /
                                                         static_cast<double>(si.dwNumberOfProcessors) : 0.0;
                if (wp == kTimerFlyoutOpen) {
                    testCpuBefore_ = pct;
                    testMemBefore_ = PrivateWorkingSetMB();
                    flyout_.Open(inst_, tray_.IconRect(), true);
                    SetTimer(wnd, kTimerFlyoutClose, 6000, nullptr);
                } else if (wp == kTimerFlyoutClose) {
                    testCpuOpen_ = pct;
                    testMemOpen_ = PrivateWorkingSetMB();
                    testLatencyMs_ = flyout_.OpenLatencyMs();
                    flyout_.Close();
                    SetTimer(wnd, kTimerFlyoutAfter, 6000, nullptr);
                } else if (wp == kTimerFlyoutAfter) {
                    testCpuAfter_ = pct;
                    testMemAfter_ = PrivateWorkingSetMB();
                }
                testMark_ = NowSeconds();
                testMarkCpu_ = ProcessCpuSeconds();
            }
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
        case WM_SETTINGCHANGE:
            if (msg != WM_SETTINGCHANGE || wp == SPI_SETWORKAREA) {
                // Debounce: monitors often report several changes in a row.
                SetTimer(wnd, kTimerRebuild, 500, nullptr);
            }
            return 0;
        case WM_ENDSESSION:
            if (wp) { ReleaseGpuResources(); DestroyTargets(); if (!opt_.windowed) RestoreOriginalWallpaper(); }
            return 0;
        default:
            return DefWindowProcW(wnd, msg, wp, lp);
    }
}

bool App::CreateTargets() {
    DestroyTargets();
    if (opt_.noLayered) host_.SetLayeredOverride(false);
    if (!host_.Attach(opt_.windowed)) { Log(L"Desktop attach failed"); return false; }
    Log(L"Host mode: %ls", HostModeName(host_.Mode()));
    std::vector<MonitorInfo> monitors = EnumerateMonitors();
    if (opt_.windowed && monitors.size() > 1) monitors.resize(1);
    for (const MonitorInfo& m : monitors) {
        RenderTarget t;
        t.monitor = m.handle;
        t.rect = m.rect;
        t.wnd = host_.CreateWallpaperWindow(m.rect, inst_, kWallpaperClass);
        if (!t.wnd) continue;
        if (opt_.windowed) {
            // The debug window renders at its client size.
            RECT cr;
            GetClientRect(t.wnd, &cr);
            t.rect = {m.rect.left, m.rect.top, m.rect.left + cr.right, m.rect.top + cr.bottom};
        }
        targets_.push_back(t);
    }
    return !targets_.empty();
}

void App::DestroyTargets() {
    for (RenderTarget& t : targets_) {
        renderer_.ReleaseTarget(t);
        if (t.wnd) DestroyWindow(t.wnd);
    }
    targets_.clear();
}

bool App::CreateGpuResources() {
    if (targets_.empty() && !CreateTargets()) return false;
    if (!renderer_.CreateDevice()) return false;
    // Flip model everywhere (cheapest, and the only one DWM composites inside
    // Progman on 24H2); CreateTarget falls back to bit-blt if flip fails.
    const bool bitblt = opt_.swapOverride == 2;
    for (RenderTarget& t : targets_) {
        if (!t.swap) renderer_.CreateTarget(t, bitblt, settings_.renderScale);
    }
    sourceError_ = !LoadSource();
    if (sourceError_) ReportSourceError();
    return true;
}

void App::ReportSourceError() {
    // Never fail silently: a black wallpaper with no explanation is the worst outcome.
    std::wstring msg(lastError_.begin(), lastError_.end());   // MF/compiler messages are ASCII
    if (msg.empty()) msg = L"Unknown error.";
    tray_.ShowError(L"LiteWall could not play this wallpaper", msg);
    UpdateTooltip();
}

void App::ReleaseGpuResources() {
    if (video_.IsOpen()) {
        videoResumePos_ = video_.Position();
        video_.Close();
    }
    for (RenderTarget& t : targets_) renderer_.ReleaseTarget(t);
    renderer_.ReleaseDevice();
}

void App::UpdateFrameInterval() {
    double fps = settings_.fps;
    // No point waking up more often than the video produces frames.
    const double videoFps = video_.IsOpen() ? video_.FrameRate() * settings_.speed : 0.0;
    if (videoFps > 1.0 && videoFps < fps) fps = videoFps;
    frameInterval_ = 1.0 / fps;
}

bool App::LoadSource() {
    lastError_.clear();
    forceRedraw_ = true;
    if (settings_.source == SourceType::Video) {
        renderer_.ReleaseWallpaperShader();
        const bool ok = video_.Open(settings_.path, renderer_.Device(), &lastError_);
        if (ok && videoResumePos_ > 0.0) video_.Seek(videoResumePos_);
        videoResumePos_ = -1.0;
        UpdateFrameInterval();
        if (!ok) Log(L"Video error: %hs", lastError_.c_str());
        return ok;
    }
    if (video_.IsOpen()) video_.Close();
    videoResumePos_ = -1.0;
    UpdateFrameInterval();
    std::string body;
    ShaderLanguage lang = ShaderLanguage::Hlsl;
    if (settings_.source == SourceType::ShaderFile) {
        if (!ReadTextFile(settings_.path, body)) { lastError_ = "Cannot read shader file."; return false; }
        if (EndsWithI(settings_.path, L".glsl") || EndsWithI(settings_.path, L".frag")) lang = ShaderLanguage::Glsl;
    } else {
        int idx = settings_.builtinIndex;
        if (idx < 0 || idx >= kBuiltinShaderCount) idx = 0;
        body = kBuiltinShaders[idx].source;
    }
    if (!renderer_.SetWallpaperShader(BuildWallpaperShader(body, lang), &lastError_)) {
        Log(L"Shader error: %hs", lastError_.c_str());
        return false;
    }
    return true;
}

void App::RebuildAll() {
    ReleaseGpuResources();
    DestroyTargets();
    gpuReleased_ = false;
    CreateGpuResources();
    EvaluatePause();
    if (!rendering_) {
        // Paused, but make sure fresh windows show a frame rather than garbage.
        RenderFrame();
    }
}

PauseReason App::CurrentPauseReason() const {
    if (pause_.Suspended()) return PauseReason::Suspended;
    if (pause_.SessionLocked()) return PauseReason::Locked;
    if (pause_.DisplayOff()) return PauseReason::DisplayOff;
    if (settings_.paused) return PauseReason::User;
    if (settings_.pauseOnBattery && pause_.OnBattery()) return PauseReason::Battery;
    if (settings_.pauseOnFullscreen && pause_.ExclusiveFullscreen()) return PauseReason::Fullscreen;
    if (!targets_.empty() && !AnyTargetVisible()) return PauseReason::Occluded;
    if (!gpuReleased_ && !renderer_.HasDevice()) return PauseReason::NoDevice;
    return PauseReason::None;
}

void App::EvaluatePause() {
    if (!opt_.windowed) {
        pause_.ComputeOcclusion(targets_, settings_.pauseOnMaximized, settings_.pauseOnFullscreen);
    }
    UpdateActiveState();
}

void App::ReleaseForLongPause() {
    const PauseReason r = CurrentPauseReason();
    const bool desktopVisible = r == PauseReason::User || r == PauseReason::Battery;
    if (!desktopVisible && !gpuReleased_ && renderer_.HasDevice()) {
        // Nobody can see the wallpaper: free the device and swap chains and hide
        // our windows, so if the desktop shows up before we resume, Explorer's
        // static wallpaper is visible underneath instead of a black window.
        Log(L"Long pause: releasing GPU resources");
        for (RenderTarget& t : targets_) if (t.wnd && !opt_.windowed) ShowWindow(t.wnd, SW_HIDE);
        ReleaseGpuResources();
        gpuReleased_ = true;
    } else if (video_.IsOpen()) {
        // Desktop still visible: keep the last frame on screen, free the decoder.
        Log(L"Long pause: closing video decoder");
        videoResumePos_ = video_.Position();
        video_.Close();
        videoClosedForPause_ = true;
    }
    // Hand unused pages back to the OS.
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

void App::RestoreAfterRelease() {
    gpuReleased_ = false;
    if (!CreateGpuResources()) return;
    for (RenderTarget& t : targets_) if (t.wnd) ShowWindow(t.wnd, SW_SHOWNOACTIVATE);
}

bool App::AnyTargetVisible() const {
    for (const RenderTarget& t : targets_) if (!t.occluded) return true;
    return false;
}

void App::UpdateActiveState() {
    PauseReason reason = CurrentPauseReason();
    if (reason == PauseReason::None && gpuReleased_) {
        RestoreAfterRelease();
        reason = CurrentPauseReason();
    }
    const bool want = reason == PauseReason::None;
    if (want && videoClosedForPause_) {
        videoClosedForPause_ = false;
        sourceError_ = !LoadSource();
    }
    if (want && !rendering_) {
        Log(L"Resume rendering");
        forceRedraw_ = true;
        rendering_ = true;
        KillTimer(control_, kTimerRelease);
        lastFrameTime_ = NowSeconds();
        RenderFrame();                 // show a fresh frame immediately
        ScheduleNextFrame(true);
    } else if (!want && rendering_) {
        Log(L"Pause: %ls", PauseReasonText(reason));
        rendering_ = false;
        CancelWaitableTimer(timer_);
        SetTimer(control_, kTimerRelease, static_cast<UINT>(settings_.releaseAfterSeconds) * 1000u, nullptr);
    }
    UpdateTooltip();
}

std::wstring App::SourceDisplayName() const {
    if (settings_.source == SourceType::Builtin) {
        int i = settings_.builtinIndex;
        return (i >= 0 && i < kBuiltinShaderCount) ? kBuiltinShaders[i].name : kBuiltinShaders[0].name;
    }
    size_t slash = settings_.path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? settings_.path : settings_.path.substr(slash + 1);
}

void App::UpdateTooltip() {
    std::wstring tip = L"LiteWall - " + SourceDisplayName() + L"\n";
    tip += sourceError_ ? L"error loading wallpaper" : PauseReasonText(CurrentPauseReason());
    tray_.SetTooltip(tip);
}

bool App::SwitchSource(SourceType type, int builtinIndex, const std::wstring& path) {
    const Settings previous = settings_;
    settings_.source = type;
    settings_.builtinIndex = builtinIndex;
    settings_.path = path;
    settings_.PushRecent();
    if (gpuReleased_ || !renderer_.HasDevice()) {
        settings_.Save();   // loaded when rendering resumes
        UpdateTooltip();
        return true;
    }
    videoResumePos_ = -1.0;
    if (!LoadSource()) {
        std::wstring msg = L"Could not load this wallpaper:\n\n";
        msg += std::wstring(lastError_.begin(), lastError_.end());   // compiler/MF messages are ASCII
        MessageBoxW(control_, msg.c_str(), L"LiteWall", MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
        settings_ = previous;
        sourceError_ = !LoadSource();
        UpdateTooltip();
        return false;
    }
    sourceError_ = false;
    settings_.Save();
    forceRedraw_ = true;
    if (!rendering_) RenderFrame();   // show the new wallpaper even while paused
    UpdateTooltip();
    return true;
}

void App::OnTrayCommand(UINT cmd, HWND owner) {
    if (!owner) owner = control_;
    if (cmd == 0) return;
    if (cmd >= kCmdBuiltinBase && cmd < kCmdBuiltinBase + static_cast<UINT>(kBuiltinShaderCount)) {
        SwitchSource(SourceType::Builtin, static_cast<int>(cmd - kCmdBuiltinBase), L"");
        return;
    }
    if (cmd > kCmdFpsBase && cmd <= kCmdFpsBase + 240) {
        SetFps(static_cast<int>(cmd - kCmdFpsBase));
        return;
    }
    switch (cmd) {
        case kCmdOpenVideo:
        case kCmdOpenShader: {
            const bool video = cmd == kCmdOpenVideo;
            std::wstring file = BrowseForFile(owner, video ? FileKind::Video : FileKind::Shader);
            if (!file.empty()) {
                SwitchSource(video ? SourceType::Video : SourceType::ShaderFile, settings_.builtinIndex, file);
            }
            break;
        }
        case kCmdReload:
            SwitchSource(settings_.source, settings_.builtinIndex, settings_.path);
            break;
        case kCmdPause:
            settings_.paused = !settings_.paused;
            settings_.Save();
            EvaluatePause();
            break;
        case kCmdPauseOnBattery:
            settings_.pauseOnBattery = !settings_.pauseOnBattery;
            settings_.Save();
            EvaluatePause();
            break;
        case kCmdPauseOnMaximized:
            settings_.pauseOnMaximized = !settings_.pauseOnMaximized;
            settings_.Save();
            EvaluatePause();
            break;
        case kCmdAutostart:
            if (!lw::SetAutostart(!IsAutostartEnabled())) {
                tray_.ShowError(L"LiteWall", L"Could not change the Windows startup setting.");
            }
            break;
        case kCmdFitCover:
        case kCmdFitContain:
        case kCmdFitStretch:
            settings_.videoFit = static_cast<VideoFit>(cmd - kCmdFitCover);
            settings_.Save();
            forceRedraw_ = true;
            if (!rendering_) RenderFrame();
            break;
        case kCmdOpenSettingsFolder:
            ShellExecuteW(nullptr, L"open", AppDataDirectory().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case kCmdEditSettings: {
            settings_.Save();
            const std::wstring args = L"\"" + Settings::FilePath() + L"\"";
            ShellExecuteW(nullptr, L"open", L"notepad.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            break;
        }
        case kCmdOpenFlyout:
            if (!flyout_.IsOpen()) flyout_.Open(inst_, tray_.IconRect(), opt_.flyoutTest);
            break;
        case kCmdExit:
            PostQuitMessage(0);
            break;
        default:
            break;
    }
}

void App::ScheduleNextFrame(bool restart) {
    const double now = NowSeconds();
    if (restart) nextFrameTime_ = now;
    nextFrameTime_ += frameInterval_;
    // If we fell behind (system was busy/asleep), resync instead of bursting.
    if (nextFrameTime_ < now) nextFrameTime_ = now + frameInterval_ * 0.5;
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>((nextFrameTime_ - now) * 1e7);  // relative, 100 ns units
    if (due.QuadPart >= 0) due.QuadPart = -1;
    SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
}

void App::RenderFrame() {
    if (renderer_.DeviceLost()) { RebuildAll(); return; }
    if (gpuReleased_) return;
    const double now = NowSeconds();
    double dt = now - lastFrameTime_;
    if (dt > 0.25) dt = frameInterval_;   // don't jump after a pause
    lastFrameTime_ = now;
    if (rendering_) { animTime_ += dt * settings_.speed; frameCount_ += 1.0; }

    const bool isVideo = settings_.source == SourceType::Video;
    VideoFrameView frame;
    if (isVideo && !sourceError_ && video_.IsOpen()) {
        lastError_.clear();
        VideoSource::Status st = rendering_ ? video_.Advance(dt * settings_.speed) : VideoSource::Status::NoChange;
        if (st == VideoSource::Status::Error && video_.UsesHardwareDecoder()) {
            // Some hardware decoders / drivers fail on particular files after
            // opening fine. Fall back to software decoding at the same spot.
            const double pos = video_.Position();
            std::string hwError = video_.LastError();
            Log(L"Hardware decode failed (%hs), switching to software", hwError.c_str());
            std::string swError;
            if (video_.Open(settings_.path, renderer_.Device(), &swError, false)) {
                video_.Seek(pos);
                UpdateFrameInterval();
                st = video_.Advance(0.0);
                if (st == VideoSource::Status::NoChange) st = VideoSource::Status::NewFrame;
            } else {
                lastError_ = "Hardware: " + hwError + " / software: " + swError;
                st = VideoSource::Status::Error;
            }
        }
        if (st == VideoSource::Status::Error) {
            if (lastError_.empty()) lastError_ = video_.LastError();
            sourceError_ = true;
            ReportSourceError();
        } else if (st == VideoSource::Status::NoChange && !forceRedraw_) {
            return;   // same frame as last time: skip drawing and presenting entirely
        }
        video_.CurrentFrame(frame);
    }
    forceRedraw_ = false;

    bool presented = false;
    for (RenderTarget& t : targets_) {
        if (t.occluded || !t.swap) continue;
        bool drawn = false;
        if (!sourceError_) {
            drawn = isVideo ? (frame.srv0 && renderer_.DrawVideo(t, frame, settings_.videoFit))
                            : renderer_.DrawShader(t, static_cast<float>(animTime_), static_cast<float>(dt),
                                                   static_cast<float>(frameCount_));
        }
        if (!drawn) renderer_.DrawBlack(t);
        if (renderer_.Present(t)) { ++framesPresented_; presented = true; }
    }
    if (presented && rendering_) ++framesRendered_;
}

void App::WriteReport() const {
    // Plain-text run statistics, used by CI and handy for measuring usage.
    FILE* f = nullptr;
    if (_wfopen_s(&f, opt_.reportPath.c_str(), L"w") != 0 || !f) return;
    const double wall = NowSeconds() - startTime_;
    FILETIME c, e, k, u;
    double cpu = 0.0;
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
        auto toSec = [](const FILETIME& ft) {
            return static_cast<double>((static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 1e7;
        };
        cpu = toSec(k) + toSec(u);
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    char parentClass[64] = "-";
    if (host_.Parent()) GetClassNameA(host_.Parent(), parentClass, sizeof(parentClass));
    fprintf(f, "host_mode=%ls\nparent_class=%s\n", HostModeName(host_.Mode()), parentClass);
    fprintf(f, "adapter=%ls\n", renderer_.AdapterName());
    fprintf(f, "targets=%u\n", static_cast<unsigned>(targets_.size()));
    for (const RenderTarget& t : targets_) {
        RECT wr{};
        if (t.wnd) GetWindowRect(t.wnd, &wr);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        if (t.swap) t.swap->GetDesc1(&sd);
        fprintf(f, "target rect=%ld,%ld,%ld,%ld swap=%ux%u effect=%d occluded=%d visible=%d window=%ld,%ld,%ld,%ld\n",
                t.rect.left, t.rect.top, t.rect.right, t.rect.bottom, t.width, t.height, static_cast<int>(sd.SwapEffect),
                t.occluded ? 1 : 0, t.wnd && IsWindowVisible(t.wnd) ? 1 : 0, wr.left, wr.top, wr.right, wr.bottom);
    }
    fprintf(f, "%s", host_.DescribeTree().c_str());
    fprintf(f, "source_error=%d %s\n", sourceError_ ? 1 : 0, lastError_.c_str());
    fprintf(f, "fps_cap=%d\nwall_seconds=%.2f\nframes_presented=%llu\n", settings_.fps, wall, framesPresented_);
    fprintf(f, "cpu_seconds=%.3f\ncpu_percent_of_one_core=%.2f\ncpu_percent_total=%.2f\n", cpu,
            wall > 0 ? cpu / wall * 100.0 : 0.0,
            wall > 0 ? cpu / wall * 100.0 / static_cast<double>(si.dwNumberOfProcessors) : 0.0);
    fprintf(f, "working_set_mb=%.1f\npeak_working_set_mb=%.1f\nprivate_mb=%.1f\n",
            static_cast<double>(pmc.WorkingSetSize) / 1048576.0, static_cast<double>(pmc.PeakWorkingSetSize) / 1048576.0,
            static_cast<double>(pmc.PrivateUsage) / 1048576.0);
    fprintf(f, "private_working_set_mb=%.1f\n", PrivateWorkingSetMB());
    if (opt_.flyoutTest) {
        fprintf(f, "flyout_open_latency_ms=%.1f\n", testLatencyMs_);
        fprintf(f, "flyout_mem_before_mb=%.1f\nflyout_mem_open_mb=%.1f\nflyout_mem_after_mb=%.1f\n", testMemBefore_,
                testMemOpen_, testMemAfter_);
        fprintf(f, "flyout_cpu_before_pct=%.2f\nflyout_cpu_open_pct=%.2f\nflyout_cpu_after_pct=%.2f\n", testCpuBefore_,
                testCpuOpen_, testCpuAfter_);
    }
    fclose(f);
}

// =============================================================================
// Flyout
// =============================================================================

void App::ToggleFlyout() {
    if (flyout_.IsOpen()) { flyout_.Close(); return; }
    // The click on the tray icon that closed the flyout (focus loss) must not
    // reopen it straight away.
    if (flyout_.RecentlyClosed()) return;
    flyout_.Open(inst_, tray_.IconRect(), opt_.flyoutTest);
}

TrayMenuState App::MenuState() const {
    TrayMenuState st;
    for (int i = 0; i < kBuiltinShaderCount; ++i) st.builtinNames.push_back(kBuiltinShaders[i].name);
    st.activeBuiltin = settings_.source == SourceType::Builtin ? settings_.builtinIndex : -1;
    st.videoActive = settings_.source == SourceType::Video;
    st.shaderFileActive = settings_.source == SourceType::ShaderFile;
    st.currentFile = settings_.path;
    st.fps = settings_.fps;
    st.paused = settings_.paused;
    st.pauseOnBattery = settings_.pauseOnBattery;
    st.pauseOnMaximized = settings_.pauseOnMaximized;
    st.autostart = IsAutostartEnabled();
    st.videoFit = static_cast<int>(settings_.videoFit);
    return st;
}

FlyoutModel App::GetFlyoutModel() {
    FlyoutModel m;
    m.wallpaperName = DisplayNameFor(settings_.source, settings_.builtinIndex, settings_.path);
    m.paused = settings_.paused;
    const PauseReason r = CurrentPauseReason();
    m.autoPaused = sourceError_ || (r != PauseReason::None && r != PauseReason::User);
    const std::wstring current = Settings::EncodeSource(settings_.source, settings_.builtinIndex, settings_.path);
    for (const std::wstring& e : settings_.recent) {
        SourceType t;
        int b;
        std::wstring p;
        if (!Settings::DecodeSource(e, t, b, p)) continue;
        FlyoutModel::Tile tile;
        tile.name = DisplayNameFor(t, b, p);
        tile.selected = _wcsicmp(e.c_str(), current.c_str()) == 0;
        m.tiles.push_back(tile);
    }
    m.fps = settings_.fps;
    m.renderScalePercent = static_cast<int>(settings_.renderScale * 100.0f + 0.5f);
    m.speed = settings_.speed;
    m.pauseOnBattery = settings_.pauseOnBattery;
    m.pauseForFullscreen = settings_.pauseOnFullscreen;
    m.autostart = IsAutostartEnabled();
    return m;
}

double App::ProcessCpuSeconds() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0.0;
    auto toSec = [](const FILETIME& ft) {
        return static_cast<double>((static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 1e7;
    };
    return toSec(k) + toSec(u);
}

double App::PrivateWorkingSetMB() {
    ProcessMemoryCountersEx2 pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)) &&
        pmc.PrivateWorkingSetSize) {
        return static_cast<double>(pmc.PrivateWorkingSetSize) / 1048576.0;
    }
    PROCESS_MEMORY_COUNTERS_EX old{};
    old.cb = sizeof(old);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&old), sizeof(old));
    return static_cast<double>(old.PrivateUsage) / 1048576.0;
}

FlyoutStats App::GetFlyoutStats() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const double cores = static_cast<double>(si.dwNumberOfProcessors);
    const double now = NowSeconds(), cpu = ProcessCpuSeconds();
    const double dt = now - statsTime_;
    FlyoutStats s;
    if (statsTime_ > 0.0 && dt > 0.2 && dt < 5.0) {
        s.fps = static_cast<double>(framesRendered_ - statsFrames_) / dt;
        s.cpuPercent = (cpu - statsCpu_) / dt * 100.0 / cores;
    } else {
        // First sample after opening: no interval yet.
        s.fps = 1.0 / frameInterval_;
        s.cpuPercent = now > startTime_ ? cpu / (now - startTime_) * 100.0 / cores : 0.0;
    }
    if (!rendering_) s.fps = 0.0;
    statsTime_ = now;
    statsCpu_ = cpu;
    statsFrames_ = framesRendered_;
    s.memoryMB = PrivateWorkingSetMB();
    return s;
}

void App::TogglePause() {
    settings_.paused = !settings_.paused;
    settings_.Save();
    EvaluatePause();
}

void App::SelectRecent(int index) {
    if (index < 0 || static_cast<size_t>(index) >= settings_.recent.size()) return;
    SourceType t;
    int b;
    std::wstring p;
    if (!Settings::DecodeSource(settings_.recent[static_cast<size_t>(index)], t, b, p)) return;
    // Keep the grid order stable while the user clicks through it; only new
    // wallpapers (file picker, library) move to the front.
    const std::vector<std::wstring> order = settings_.recent;
    if (t == SourceType::Builtin) p.clear();
    if (t == settings_.source && b == settings_.builtinIndex && p == settings_.path) return;
    SwitchSource(t, t == SourceType::Builtin ? b : settings_.builtinIndex, p);
    settings_.recent = order;
    settings_.Save();
}

void App::AddWallpaper(HWND owner) {
    const std::wstring file = BrowseForFile(owner, FileKind::Any);
    if (file.empty()) return;
    SwitchSource(IsShaderPath(file) ? SourceType::ShaderFile : SourceType::Video, settings_.builtinIndex, file);
}

void App::ShowLibraryMenu(HWND owner, POINT pt) {
    OnTrayCommand(lw::ShowLibraryMenu(owner, pt, MenuState()), owner);
}

void App::ShowSettingsMenu(HWND owner, POINT pt) {
    OnTrayCommand(lw::ShowSettingsMenu(owner, pt, MenuState()), owner);
}

void App::SetFps(int fps) {
    settings_.fps = fps;
    UpdateFrameInterval();
    settings_.Save();
}

void App::SetRenderScale(int percent) {
    settings_.renderScale = static_cast<float>(percent) / 100.0f;
    settings_.Save();
    for (RenderTarget& t : targets_) {
        if (t.swap) renderer_.ResizeTarget(t, settings_.renderScale);
    }
    forceRedraw_ = true;
    if (!rendering_ && !gpuReleased_) RenderFrame();
}

void App::SetSpeed(double speed) {
    settings_.speed = speed;
    UpdateFrameInterval();
    settings_.Save();
}

void App::SetPauseOnBattery(bool on) {
    settings_.pauseOnBattery = on;
    settings_.Save();
    EvaluatePause();
}

void App::SetPauseForFullscreen(bool on) {
    // One switch for both: exclusive fullscreen apps and maximized windows.
    settings_.pauseOnFullscreen = on;
    settings_.pauseOnMaximized = on;
    settings_.Save();
    EvaluatePause();
}

void App::SetAutostart(bool on) {
    if (!lw::SetAutostart(on)) tray_.ShowError(L"LiteWall", L"Could not change the Windows startup setting.");
}

void App::ExitApp() { PostQuitMessage(0); }

void App::OnFlyoutClosed() {
    // Direct2D/DirectWrite objects and the thumbnails are gone; hand the freed
    // pages back so memory returns to where it was before opening.
    HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

bool App::GetThumbnail(int index, UINT w, UINT h, std::vector<uint8_t>& bgra) {
    if (index < 0 || static_cast<size_t>(index) >= settings_.recent.size() || w == 0 || h == 0) return false;
    const std::wstring& entry = settings_.recent[static_cast<size_t>(index)];
    SourceType t;
    int b;
    std::wstring p;
    if (!Settings::DecodeSource(entry, t, b, p)) return false;

    // Disk cache: %APPDATA%\LiteWall\thumbs\<hash>.bgra, keyed by the entry, the
    // size, and the file's size + timestamp (so edited files re-render).
    unsigned long long key = Fnv1a(entry.data(), entry.size() * sizeof(wchar_t));
    const UINT dims[3] = {w, h, 1};   // last value: cache format version
    key = Fnv1a(dims, sizeof(dims), key);
    if (t != SourceType::Builtin) {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return false;
        key = Fnv1a(&fa.ftLastWriteTime, sizeof(fa.ftLastWriteTime), key);
        key = Fnv1a(&fa.nFileSizeLow, sizeof(fa.nFileSizeLow), key);
    } else {
        const char* src = kBuiltinShaders[b >= 0 && b < kBuiltinShaderCount ? b : 0].source;
        key = Fnv1a(src, strlen(src), key);
    }
    const std::wstring dir = AppDataDirectory() + L"\\thumbs";
    wchar_t name[40];
    swprintf(name, 40, L"\\%016llx.bgra", key);
    const std::wstring file = dir + name;
    const size_t bytes = static_cast<size_t>(w) * h * 4;

    HANDLE fh = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        bgra.resize(bytes);
        DWORD read = 0;
        const bool ok = ReadFile(fh, bgra.data(), static_cast<DWORD>(bytes), &read, nullptr) && read == bytes;
        CloseHandle(fh);
        if (ok) return true;
    }
    if (!RenderThumbnail(t, b, p, w, h, bgra) || bgra.size() != bytes) return false;
    for (size_t i = 3; i < bytes; i += 4) bgra[i] = 255;   // opaque (premultiplied == straight)
    CreateDirectoryW(dir.c_str(), nullptr);
    fh = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(fh, bgra.data(), static_cast<DWORD>(bytes), &written, nullptr);
        CloseHandle(fh);
    }
    return true;
}

bool App::RenderThumbnail(SourceType type, int builtinIndex, const std::wstring& path, UINT w, UINT h,
                          std::vector<uint8_t>& bgra) {
    // Use the wallpaper's device; if it was released for a long pause, a
    // temporary one that is freed again right after.
    Renderer temp;
    Renderer* r = &renderer_;
    if (!renderer_.HasDevice()) {
        if (!temp.CreateDevice()) return false;
        r = &temp;
    }
    if (type == SourceType::Video) {
        VideoSource v;
        std::string err;
        if (!v.Open(path, r->Device(), &err)) return false;
        // Skip a possible fade-in: grab a frame about a second in.
        if (v.DurationSeconds() > 2.0) v.Seek(1.0);
        bool got = false;
        for (int i = 0; i < 60 && !got; ++i) {
            const VideoSource::Status st = v.Advance(1.0 / 30.0);
            if (st == VideoSource::Status::Error) break;
            got = st != VideoSource::Status::NoChange;
        }
        VideoFrameView view;
        RenderTarget t;
        ComPtr<ID3D11Texture2D> tex;
        UINT rw = 0, rh = 0;
        const bool ok = got && v.CurrentFrame(view) && r->CreateOffscreenTarget(t, w, h, tex) &&
                        r->DrawVideo(t, view, VideoFit::Cover) && r->Readback(tex.Get(), bgra, rw, rh);
        r->ReleaseTarget(t);
        v.Close();
        return ok;
    }
    std::string body;
    ShaderLanguage lang = ShaderLanguage::Hlsl;
    if (type == SourceType::ShaderFile) {
        if (!ReadTextFile(path, body)) return false;
        if (EndsWithI(path, L".glsl") || EndsWithI(path, L".frag")) lang = ShaderLanguage::Glsl;
    } else {
        body = kBuiltinShaders[builtinIndex >= 0 && builtinIndex < kBuiltinShaderCount ? builtinIndex : 0].source;
    }
    return r->RenderShaderToPixels(BuildWallpaperShader(body, lang), w, h, 12.0f, bgra, nullptr);
}

}  // namespace lw
