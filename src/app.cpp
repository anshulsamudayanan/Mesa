#include "app.h"

#include "builtin_shaders.h"
#include "shaders.h"

#include <psapi.h>
#include <shellapi.h>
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
                case WM_CONTEXTMENU:
                case NIN_SELECT:
                case NIN_KEYSELECT: {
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
                    OnTrayCommand(tray_.ShowMenu(st));
                    break;
                }
                default: break;
            }
            return 0;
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
    if (video_.IsOpen() && video_.FrameRate() > 1.0 && video_.FrameRate() < fps) fps = video_.FrameRate();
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

void App::OnTrayCommand(UINT cmd) {
    if (cmd == 0) return;
    if (cmd >= kCmdBuiltinBase && cmd < kCmdBuiltinBase + static_cast<UINT>(kBuiltinShaderCount)) {
        SwitchSource(SourceType::Builtin, static_cast<int>(cmd - kCmdBuiltinBase), L"");
        return;
    }
    if (cmd > kCmdFpsBase && cmd <= kCmdFpsBase + 240) {
        settings_.fps = static_cast<int>(cmd - kCmdFpsBase);
        UpdateFrameInterval();
        settings_.Save();
        return;
    }
    switch (cmd) {
        case kCmdOpenVideo:
        case kCmdOpenShader: {
            const bool video = cmd == kCmdOpenVideo;
            std::wstring file = BrowseForFile(control_, video);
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
            if (!SetAutostart(!IsAutostartEnabled())) {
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
    if (rendering_) { animTime_ += dt; frameCount_ += 1.0; }

    const bool isVideo = settings_.source == SourceType::Video;
    VideoFrameView frame;
    if (isVideo && !sourceError_ && video_.IsOpen()) {
        lastError_.clear();
        VideoSource::Status st = rendering_ ? video_.Advance(dt) : VideoSource::Status::NoChange;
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

    for (RenderTarget& t : targets_) {
        if (t.occluded || !t.swap) continue;
        bool drawn = false;
        if (!sourceError_) {
            drawn = isVideo ? (frame.srv0 && renderer_.DrawVideo(t, frame, settings_.videoFit))
                            : renderer_.DrawShader(t, static_cast<float>(animTime_), static_cast<float>(dt),
                                                   static_cast<float>(frameCount_));
        }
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
