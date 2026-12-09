#include "desktop.h"

#include <shellscalingapi.h>

#include <cstdio>

namespace lw {

namespace {

constexpr UINT kSpawnWorkerW = 0x052C;  // undocumented Progman message

BOOL CALLBACK MonitorEnumProc(HMONITOR mon, HDC, LPRECT, LPARAM user) {
    auto* list = reinterpret_cast<std::vector<MonitorInfo>*>(user);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return TRUE;
    MonitorInfo info;
    info.handle = mon;
    info.rect = mi.rcMonitor;
    info.work = mi.rcWork;
    wcsncpy_s(info.device, mi.szDevice, _TRUNCATE);
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy))) info.dpi = dx;
    list->push_back(info);
    return TRUE;
}

struct LegacySearch {
    HWND workerW = nullptr;
};

BOOL CALLBACK FindLegacyWorkerW(HWND top, LPARAM user) {
    // The top-level window that hosts SHELLDLL_DefView is followed (in Z-order)
    // by the WorkerW we should draw into.
    if (FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr)) {
        auto* s = reinterpret_cast<LegacySearch*>(user);
        s->workerW = FindWindowExW(nullptr, top, L"WorkerW", nullptr);
    }
    return TRUE;
}

void SpawnWorkerW(HWND progman, WPARAM wp, LPARAM lp) {
    DWORD_PTR result = 0;
    SendMessageTimeoutW(progman, kSpawnWorkerW, wp, lp, SMTO_NORMAL, 1000, &result);
}

wchar_t g_originalWallpaper[MAX_PATH] = {};

}  // namespace

std::vector<MonitorInfo> EnumerateMonitors() {
    std::vector<MonitorInfo> list;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&list));
    return list;
}

const wchar_t* HostModeName(HostMode m) {
    switch (m) {
        case HostMode::Legacy: return L"WorkerW (legacy)";
        case HostMode::Progman24H2: return L"Progman (Windows 11 24H2+)";
        case HostMode::Windowed: return L"windowed (debug)";
        default: return L"none";
    }
}

bool DesktopHost::Attach(bool windowedDebug) {
    mode_ = HostMode::None;
    parent_ = defView_ = workerW_ = nullptr;
    if (windowedDebug) {
        mode_ = HostMode::Windowed;
        return true;
    }

    progman_ = FindWindowW(L"Progman", nullptr);
    if (!progman_) return false;

    // Ask Progman to create the WorkerW behind the icons. Explorer
    // reference-counts this request: only fall back to the legacy (0, 0) form
    // if the first form produced nothing, otherwise the WorkerW gets destroyed.
    SpawnWorkerW(progman_, 0xD, 0x1);
    defView_ = FindWindowExW(progman_, nullptr, L"SHELLDLL_DefView", nullptr);
    workerW_ = FindWindowExW(progman_, nullptr, L"WorkerW", nullptr);

    if (!defView_) {
        LegacySearch s;
        EnumWindows(FindLegacyWorkerW, reinterpret_cast<LPARAM>(&s));
        if (!s.workerW) {
            SpawnWorkerW(progman_, 0, 0);
            EnumWindows(FindLegacyWorkerW, reinterpret_cast<LPARAM>(&s));
        }
        if (s.workerW) {
            mode_ = HostMode::Legacy;
            parent_ = s.workerW;
            Log(L"Attached: legacy WorkerW %p", static_cast<void*>(parent_));
            return true;
        }
        // Re-check: the icons may have moved into Progman meanwhile.
        defView_ = FindWindowExW(progman_, nullptr, L"SHELLDLL_DefView", nullptr);
        workerW_ = FindWindowExW(progman_, nullptr, L"WorkerW", nullptr);
    }

    if (defView_) {
        // Windows 11 24H2+ (or a shell that keeps the icons inside Progman):
        // our windows become layered children of Progman, between the icon
        // view (above us) and the system WorkerW / static wallpaper (below us).
        mode_ = HostMode::Progman24H2;
        parent_ = progman_;
        Log(L"Attached: Progman 24H2 mode (DefView %p, WorkerW %p)",
            static_cast<void*>(defView_), static_cast<void*>(workerW_));
        return true;
    }
    return false;
}

bool DesktopHost::IsAlive() const {
    if (mode_ == HostMode::Windowed) return true;
    if (!parent_ || !IsWindow(parent_)) return false;
    if (mode_ == HostMode::Progman24H2 && defView_ && !IsWindow(defView_)) return false;
    return true;
}

HWND DesktopHost::CreateWallpaperWindow(const RECT& r, HINSTANCE inst, const wchar_t* className) {
    const int w = r.right - r.left, h = r.bottom - r.top;
    HWND wnd = nullptr;
    if (mode_ == HostMode::Windowed) {
        // Debug mode: a normal window, scaled down so it's easy to look at.
        RECT wr{0, 0, w / 2, h / 2};
        AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
        wnd = CreateWindowExW(0, className, L"LiteWall (debug window)",
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE, r.left + 40, r.top + 40,
                              wr.right - wr.left, wr.bottom - wr.top, nullptr, nullptr, inst,
                              nullptr);
        return wnd;
    }

    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW;
    const bool layered = mode_ == HostMode::Progman24H2 && layered_;
    if (layered) ex |= WS_EX_LAYERED;
    // Create as a popup first, then re-parent: creating directly as a child of
    // another process' window is less reliable across shell versions.
    wnd = CreateWindowExW(ex, className, L"LiteWall", WS_POPUP, 0, 0, w, h, nullptr, nullptr,
                          inst, nullptr);
    if (!wnd) return nullptr;
    if (layered) {
        // Fully opaque layered window: needed for DWM to composite it inside Progman.
        SetLayeredWindowAttributes(wnd, 0, 255, LWA_ALPHA);
    }
    LONG_PTR style = GetWindowLongPtrW(wnd, GWL_STYLE);
    style = (style & ~static_cast<LONG_PTR>(WS_POPUP)) | WS_CHILD;
    SetWindowLongPtrW(wnd, GWL_STYLE, style);
    if (!SetParent(wnd, parent_)) {
        Log(L"SetParent failed: %lu", GetLastError());
        DestroyWindow(wnd);
        return nullptr;
    }
    Place(wnd, r);
    ShowWindow(wnd, SW_SHOWNOACTIVATE);
    return wnd;
}

void DesktopHost::Place(HWND wnd, const RECT& screenRect) const {
    if (mode_ == HostMode::Windowed) return;
    // Convert screen coordinates into the parent's client coordinates (the
    // parent spans the whole virtual desktop, whose origin may be negative).
    POINT pts[2] = {{screenRect.left, screenRect.top}, {screenRect.right, screenRect.bottom}};
    MapWindowPoints(HWND_DESKTOP, parent_, pts, 2);
    HWND insertAfter = HWND_TOP;
    UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
    if (mode_ == HostMode::Progman24H2 && defView_) insertAfter = defView_;  // just below icons
    else if (mode_ == HostMode::Legacy) flags |= SWP_NOZORDER;
    SetWindowPos(wnd, insertAfter, pts[0].x, pts[0].y, pts[1].x - pts[0].x, pts[1].y - pts[0].y,
                 flags);
    if (mode_ == HostMode::Progman24H2 && workerW_ && IsWindow(workerW_)) {
        // Keep the system WorkerW (static wallpaper) underneath us.
        SetWindowPos(workerW_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

std::string DesktopHost::DescribeTree() const {
    std::string out;
    if (!parent_) return out;
    char line[256];
    char cls[64];
    GetClassNameA(parent_, cls, sizeof(cls));
    snprintf(line, sizeof(line), "parent %s exstyle=0x%08lx\n", cls,
             static_cast<unsigned long>(GetWindowLongPtrW(parent_, GWL_EXSTYLE)));
    out += line;
    int n = 0;
    for (HWND c = GetWindow(parent_, GW_CHILD); c && n < 32; c = GetWindow(c, GW_HWNDNEXT), ++n) {
        RECT r{};
        GetWindowRect(c, &r);
        GetClassNameA(c, cls, sizeof(cls));
        snprintf(line, sizeof(line), "  child[%d] %-20s visible=%d exstyle=0x%08lx rect=%ld,%ld,%ld,%ld\n", n, cls,
                 IsWindowVisible(c) ? 1 : 0, static_cast<unsigned long>(GetWindowLongPtrW(c, GWL_EXSTYLE)),
                 r.left, r.top, r.right, r.bottom);
        out += line;
    }
    return out;
}

void RememberOriginalWallpaper() {
    SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, g_originalWallpaper, 0);
}

void RestoreOriginalWallpaper() {
    // Re-applying the wallpaper makes Explorer repaint the desktop, wiping
    // whatever our (now destroyed) windows left on the WorkerW. No INI update,
    // so the user's setting is untouched. An empty path restores a solid color.
    if (g_originalWallpaper[0] == 0) {
        SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, g_originalWallpaper, 0);
    }
    SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, g_originalWallpaper, SPIF_SENDCHANGE);
}

}  // namespace lw
