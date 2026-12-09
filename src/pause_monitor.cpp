#include "pause_monitor.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <wtsapi32.h>

namespace mesa {

namespace {

// Local copies so we don't depend on initguid/powrprof link quirks.
const GUID kConsoleDisplayState = {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
const GUID kAcDcPowerSource = {0x5d3e9a59, 0xe9d5, 0x4b00, {0xa6, 0xbd, 0xff, 0x34, 0xff, 0x51, 0x65, 0x48}};

PauseMonitor* g_monitor = nullptr;   // WinEvent callbacks carry no user pointer

void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (g_monitor) g_monitor->OnWinEvent(event, hwnd, idObject, idChild);
}

bool IsCloaked(HWND w) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

bool IsShellWindow(HWND w) {
    wchar_t cls[64];
    if (!GetClassNameW(w, cls, 64)) return false;
    return !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd") ||
           !wcscmp(cls, L"Shell_SecondaryTrayWnd") || !wcscmp(cls, L"MesaWallpaper_Wallpaper");
}

bool Contains(const RECT& outer, const RECT& inner, LONG tolerance) {
    return outer.left <= inner.left + tolerance && outer.top <= inner.top + tolerance &&
           outer.right >= inner.right - tolerance && outer.bottom >= inner.bottom - tolerance;
}

struct OcclusionScan {
    std::vector<RenderTarget>* targets;
    std::vector<RECT> work;
    bool checkMaximized;
    bool checkFullscreen;
};

BOOL CALLBACK ScanWindow(HWND w, LPARAM user) {
    auto* s = reinterpret_cast<OcclusionScan*>(user);
    if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return TRUE;              // click-through overlays
    if (ex & WS_EX_LAYERED) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(w, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha < 200) {
            return TRUE;                                  // mostly see-through
        }
    }
    if (IsShellWindow(w) || IsCloaked(w)) return TRUE;   // other virtual desktop / UWP hidden

    RECT r{};
    if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(w, &r);
    for (size_t i = 0; i < s->targets->size(); ++i) {
        RenderTarget& t = (*s->targets)[i];
        if (t.occluded) continue;
        if (s->checkFullscreen && Contains(r, t.rect, 2)) t.occluded = true;
        else if (s->checkMaximized && Contains(r, s->work[i], 2)) t.occluded = true;
    }
    return TRUE;
}

}  // namespace

bool PauseMonitor::Start(HWND control) {
    control_ = control;
    g_monitor = this;
    const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    // Low-frequency global events only; see HookForegroundProcess for moves.
    globalHooks_[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, WinEventProc, 0, 0, flags);
    globalHooks_[1] = SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr, WinEventProc, 0, 0, flags);
    globalHooks_[2] = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, WinEventProc, 0, 0, flags);
    globalHooks_[3] = SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, WinEventProc, 0, 0, flags);
    HookForegroundProcess(GetForegroundWindow());

    wtsRegistered_ = WTSRegisterSessionNotification(control, NOTIFY_FOR_THIS_SESSION) != FALSE;
    // Both registrations immediately deliver the current state as a message.
    displayNotify_ = RegisterPowerSettingNotification(control, &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    powerSourceNotify_ = RegisterPowerSettingNotification(control, &kAcDcPowerSource, DEVICE_NOTIFY_WINDOW_HANDLE);
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps)) onBattery_ = ps.ACLineStatus == 0;
    return true;
}

void PauseMonitor::Stop() {
    for (HWINEVENTHOOK& h : globalHooks_) { if (h) UnhookWinEvent(h); h = nullptr; }
    if (locationHook_) { UnhookWinEvent(locationHook_); locationHook_ = nullptr; }
    if (wtsRegistered_) { WTSUnRegisterSessionNotification(control_); wtsRegistered_ = false; }
    if (displayNotify_) { UnregisterPowerSettingNotification(displayNotify_); displayNotify_ = nullptr; }
    if (powerSourceNotify_) { UnregisterPowerSettingNotification(powerSourceNotify_); powerSourceNotify_ = nullptr; }
    if (control_) KillTimer(control_, kTimerOcclusion);
    if (g_monitor == this) g_monitor = nullptr;
}

void PauseMonitor::HookForegroundProcess(HWND fg) {
    // EVENT_OBJECT_LOCATIONCHANGE is very chatty system-wide (it fires for the
    // mouse cursor too), so listen to it only for the foreground app: that is
    // the window that gets maximized / restored / dragged.
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid == locationPid_ && locationHook_) return;
    if (locationHook_) { UnhookWinEvent(locationHook_); locationHook_ = nullptr; }
    locationPid_ = pid;
    if (pid && pid != GetCurrentProcessId()) {
        locationHook_ = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                                        WinEventProc, pid, 0, WINEVENT_OUTOFCONTEXT);
    }
}

void PauseMonitor::OnWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (event == EVENT_SYSTEM_FOREGROUND) {
        HookForegroundProcess(hwnd);
        ScheduleCheck();
        return;
    }
    // Only top-level windows themselves matter (not carets, cursors, children).
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) return;
    ScheduleCheck();
}

void PauseMonitor::ScheduleCheck() {
    // Debounce: bursts of events (e.g. dragging a window) cause one check per 200 ms.
    if (checkPending_ || !control_) return;
    checkPending_ = true;
    SetTimer(control_, kTimerOcclusion, 200, nullptr);
}

bool PauseMonitor::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == kTimerOcclusion) {
                KillTimer(control_, kTimerOcclusion);
                checkPending_ = false;
                return true;
            }
            return false;
        case WM_WTSSESSION_CHANGE:
            switch (wp) {
                case WTS_SESSION_LOCK: locked_ = true; return true;
                case WTS_SESSION_UNLOCK: locked_ = false; return true;
                case WTS_CONSOLE_DISCONNECT:
                case WTS_REMOTE_DISCONNECT: disconnected_ = true; return true;
                case WTS_CONSOLE_CONNECT:
                case WTS_REMOTE_CONNECT: disconnected_ = false; return true;
                default: return false;
            }
        case WM_POWERBROADCAST:
            if (wp == PBT_POWERSETTINGCHANGE && lp) {
                const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (s->DataLength < sizeof(DWORD)) return false;
                const DWORD v = *reinterpret_cast<const DWORD*>(s->Data);
                if (IsEqualGUID(s->PowerSetting, kConsoleDisplayState)) {
                    displayOff_ = v == 0;           // 0 off, 1 on, 2 dimmed
                    return true;
                }
                if (IsEqualGUID(s->PowerSetting, kAcDcPowerSource)) {
                    onBattery_ = v != 0;            // 0 AC, 1 DC (battery), 2 short-term (UPS)
                    return true;
                }
            } else if (wp == PBT_APMSUSPEND) {
                suspended_ = true;
                return true;
            } else if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
                suspended_ = false;
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool PauseMonitor::ExclusiveFullscreen() const {
    QUERY_USER_NOTIFICATION_STATE state;
    if (FAILED(SHQueryUserNotificationState(&state))) return false;
    return state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE;
}

void PauseMonitor::ComputeOcclusion(std::vector<RenderTarget>& targets, bool checkMaximized, bool checkFullscreen) const {
    OcclusionScan s{&targets, {}, checkMaximized, checkFullscreen};
    for (RenderTarget& t : targets) {
        t.occluded = false;
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT work = t.rect;
        if (t.monitor && GetMonitorInfoW(t.monitor, &mi)) work = mi.rcWork;
        s.work.push_back(work);
    }
    if (!checkMaximized && !checkFullscreen) return;
    EnumWindows(ScanWindow, reinterpret_cast<LPARAM>(&s));
}

}  // namespace mesa
