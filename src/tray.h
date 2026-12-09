// LiteWall - system tray icon and context menu (the app's only UI).
#pragma once

#include "common.h"

#include <string>
#include <vector>

namespace lw {

constexpr UINT WM_APP_TRAY = WM_APP + 1;

enum TrayCommand : UINT {
    kCmdBuiltinBase = 1000,      // + built-in shader index
    kCmdOpenVideo = 1100,
    kCmdOpenShader = 1101,
    kCmdReload = 1102,
    kCmdFpsBase = 1200,          // + fps value (15, 24, 30, 60)
    kCmdPause = 1300,
    kCmdPauseOnBattery = 1301,
    kCmdPauseOnMaximized = 1302,
    kCmdAutostart = 1303,
    kCmdFitCover = 1310,
    kCmdFitContain = 1311,
    kCmdFitStretch = 1312,
    kCmdOpenSettingsFolder = 1320,
    kCmdEditSettings = 1321,
    kCmdExit = 1400,
    kCmdOpenFlyout = 1401,
};

struct TrayMenuState {
    std::vector<std::wstring> builtinNames;
    int activeBuiltin = -1;      // -1 when a file source is active
    bool videoActive = false;
    bool shaderFileActive = false;
    std::wstring currentFile;    // shown (shortened) when a file is active
    int fps = 30;
    bool paused = false;
    bool pauseOnBattery = false;
    bool pauseOnMaximized = true;
    bool autostart = false;
    int videoFit = 0;            // 0 cover, 1 contain, 2 stretch
};

class Tray {
public:
    bool Create(HWND owner, HINSTANCE inst);
    void Destroy();
    bool Recreate();             // after Explorer restarts (TaskbarCreated)
    void SetTooltip(const std::wstring& text);
    void ShowError(const std::wstring& title, const std::wstring& text);
    // Right-click menu at the cursor ("Open", "Exit"); returns the command or 0.
    UINT ShowMiniMenu();
    // Screen rect of the icon (or of the taskbar notification area if hidden in
    // the overflow); used to put the flyout on the right monitor.
    RECT IconRect() const;

private:
    HWND owner_ = nullptr;
    HINSTANCE inst_ = nullptr;
    HICON icon_ = nullptr;
    bool added_ = false;
    std::wstring tooltip_;
};

// Menus opened from the flyout ("Library" link and the Settings button), shown
// at `pt` (screen pixels) and owned by `owner`. Return the command or 0.
UINT ShowLibraryMenu(HWND owner, POINT pt, const TrayMenuState& state);
UINT ShowSettingsMenu(HWND owner, POINT pt, const TrayMenuState& state);

enum class FileKind { Any, Video, Shader };
// Open-file dialog; returns an empty string if cancelled.
std::wstring BrowseForFile(HWND owner, FileKind kind);

}  // namespace lw
