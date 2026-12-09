#include "app.h"

#include "builtin_shaders.h"
#include "shaders.h"

#include <psapi.h>
#include <cstdio>

namespace lw {

namespace {

constexpr wchar_t kControlClass[] = L"LiteWallControl";
constexpr wchar_t kWallpaperClass[] = L"LiteWallWallpaper";
constexpr UINT_PTR kTimerExitAfter = 1;
constexpr UINT_PTR kTimerRebuild = 2;
constexpr UINT_PTR kTimerRelease = 3;

UINT g_taskbarCreatedMsg = 0;

bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    size_t n = wcslen(suffix);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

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
    frameInterval_ = 1.0 / settings_.fps;

    if (!RegisterClasses()) return 1;
    control_ = CreateWindowExW(0, kControlClass, L"LiteWall", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst_, this);
    if (!control_) return 1;
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    // Message-only windows don't get broadcasts; allow TaskbarCreated through UIPI.
    ChangeWindowMessageFilterEx(control_, g_taskbarCreatedMsg, MSGFLT_ALLOW, nullptr);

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
    pause_.Stop();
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
        SetTimer(wnd, kTimerRebuild, 1500, nullptr);
        return 0;
    }
    switch (msg) {
        case WM_TIMER:
            if (wp == kTimerExitAfter) { KillTimer(wnd, wp); PostQuitMessage(0); }
            else if (wp == kTimerRebuild) { KillTimer(wnd, wp); RebuildAll(); }
            else if (wp == kTimerRelease) { KillTimer(wnd, wp); if (!rendering_) ReleaseForLongPause(); }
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
    bool bitblt = host_.RequiresBitBltSwapChain();
    if (opt_.swapOverride == 1) bitblt = false;
    if (opt_.swapOverride == 2) bitblt = true;
    for (RenderTarget& t : targets_) {
        if (!t.swap) renderer_.CreateTarget(t, bitblt, settings_.renderScale);
    }
    sourceError_ = !LoadSource();
    return true;
}

void App::ReleaseGpuResources() {
    for (RenderTarget& t : targets_) renderer_.ReleaseTarget(t);
    renderer_.ReleaseDevice();
}

bool App::LoadSource() {
    lastError_.clear();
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
    if (want && !rendering_) {
        Log(L"Resume rendering");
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
    if (rendering_) { animTime_ += dt; frameCount_ += 1.0; }

    for (RenderTarget& t : targets_) {
        if (t.occluded || !t.swap) continue;
        bool drawn = !sourceError_ &&
                     renderer_.DrawShader(t, static_cast<float>(animTime_), static_cast<float>(dt),
                                          static_cast<float>(frameCount_));
        if (!drawn) renderer_.DrawBlack(t);
        if (renderer_.Present(t)) ++framesPresented_;
    }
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
    fclose(f);
}

}  // namespace lw
