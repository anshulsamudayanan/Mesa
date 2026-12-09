// Mesa - desktop integration: placing windows behind the desktop icons,
// monitor enumeration, and restoring the original static wallpaper.
#pragma once

#include "common.h"

#include <string>
#include <vector>

namespace mesa {

struct MonitorInfo {
    HMONITOR handle = nullptr;
    RECT rect{};     // full monitor rect, physical pixels (per-monitor DPI aware)
    RECT work{};     // work area (excludes taskbar)
    UINT dpi = 96;
    wchar_t device[32] = {};
};

std::vector<MonitorInfo> EnumerateMonitors();

enum class HostMode {
    None,
    Legacy,       // classic: our window is a child of the WorkerW behind the icons
    Progman24H2,  // Windows 11 24H2+: layered child of Progman, below SHELLDLL_DefView
    Windowed,     // --window debug mode: ordinary top-level window
};

const wchar_t* HostModeName(HostMode m);

class DesktopHost {
public:
    // Locates the window to parent wallpaper windows to. Returns false if the
    // shell isn't available (e.g. Explorer not running).
    bool Attach(bool windowedDebug);

    HostMode Mode() const { return mode_; }
    HWND Parent() const { return parent_; }
    bool IsAlive() const;

    // Creates a wallpaper child window covering `screenRect` (screen coords).
    HWND CreateWallpaperWindow(const RECT& screenRect, HINSTANCE inst, const wchar_t* className);
    // Re-positions an existing wallpaper window and fixes its Z-order.
    void Place(HWND wnd, const RECT& screenRect) const;
    // Note: flip-model swap chains are used in every mode. Verified on the
    // 24H2 shell (Windows Server 2025 CI): bit-blt presents into the layered
    // child are never composited, flip-model presents are.

    // Diagnostics: the parent's child windows in Z-order (top first), for the run report.
    std::string DescribeTree() const;

    // Debug switches (--no-layered) to compare attach variants on new shell builds.
    void SetLayeredOverride(bool layered) { layered_ = layered; }

private:
    HostMode mode_ = HostMode::None;
    HWND progman_ = nullptr;
    HWND parent_ = nullptr;
    HWND defView_ = nullptr;   // SHELLDLL_DefView (icons) when it lives in Progman
    HWND workerW_ = nullptr;   // system WorkerW (24H2: kept below our windows)
    bool layered_ = true;      // 24H2 mode: make our children layered (required by DWM)
};

// Remembers the current static wallpaper and forces Windows to repaint it.
void RememberOriginalWallpaper();
void RestoreOriginalWallpaper();

}  // namespace mesa
