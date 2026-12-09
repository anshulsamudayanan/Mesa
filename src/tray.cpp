#include "tray.h"

#include "resource.h"

#include <commdlg.h>
#include <shellapi.h>

namespace lw {

namespace {

constexpr UINT kTrayId = 1;

void InitData(NOTIFYICONDATAW& nid, HWND owner) {
    nid = NOTIFYICONDATAW{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner;
    nid.uID = kTrayId;
}

std::wstring ShortName(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (name.size() > 40) name = name.substr(0, 37) + L"...";
    // '&' would be taken as a menu accelerator.
    std::wstring out;
    for (wchar_t c : name) { out += c; if (c == L'&') out += L'&'; }
    return out;
}

}  // namespace

bool Tray::Create(HWND owner, HINSTANCE inst) {
    owner_ = owner;
    inst_ = inst;
    if (!icon_) {
        // Load at the small-icon size for the current DPI so it isn't blurry.
        icon_ = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_LITEWALL), IMAGE_ICON,
                                              GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    }
    NOTIFYICONDATAW nid;
    InitData(nid, owner);
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = icon_;
    wcsncpy_s(nid.szTip, tooltip_.empty() ? L"LiteWall" : tooltip_.c_str(), _TRUNCATE);
    added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (added_) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    return added_;
}

void Tray::Destroy() {
    if (added_) {
        NOTIFYICONDATAW nid;
        InitData(nid, owner_);
        Shell_NotifyIconW(NIM_DELETE, &nid);
        added_ = false;
    }
    if (icon_) { DestroyIcon(icon_); icon_ = nullptr; }
}

bool Tray::Recreate() {
    added_ = false;
    return Create(owner_, inst_);
}

void Tray::SetTooltip(const std::wstring& text) {
    if (text == tooltip_) return;
    tooltip_ = text;
    if (!added_) return;
    NOTIFYICONDATAW nid;
    InitData(nid, owner_);
    nid.uFlags = NIF_TIP | NIF_SHOWTIP;
    wcsncpy_s(nid.szTip, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void Tray::ShowError(const std::wstring& title, const std::wstring& text) {
    if (!added_) return;
    NOTIFYICONDATAW nid;
    InitData(nid, owner_);
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

UINT Tray::ShowMenu(const TrayMenuState& s) {
    HMENU menu = CreatePopupMenu();
    HMENU wallpaper = CreatePopupMenu();
    for (size_t i = 0; i < s.builtinNames.size(); ++i) {
        UINT flags = MF_STRING | (static_cast<int>(i) == s.activeBuiltin ? MF_CHECKED : 0);
        AppendMenuW(wallpaper, flags, kCmdBuiltinBase + i, s.builtinNames[i].c_str());
    }
    AppendMenuW(wallpaper, MF_SEPARATOR, 0, nullptr);
    std::wstring videoLabel = L"Open video file...";
    std::wstring shaderLabel = L"Open shader file...";
    if (s.videoActive) videoLabel = L"Video: " + ShortName(s.currentFile) + L" (change...)";
    if (s.shaderFileActive) shaderLabel = L"Shader: " + ShortName(s.currentFile) + L" (change...)";
    AppendMenuW(wallpaper, MF_STRING | (s.videoActive ? MF_CHECKED : 0), kCmdOpenVideo, videoLabel.c_str());
    AppendMenuW(wallpaper, MF_STRING | (s.shaderFileActive ? MF_CHECKED : 0), kCmdOpenShader, shaderLabel.c_str());
    if (s.shaderFileActive || s.videoActive) AppendMenuW(wallpaper, MF_STRING, kCmdReload, L"Reload file");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(wallpaper), L"Wallpaper");

    HMENU fps = CreatePopupMenu();
    const int choices[] = {15, 24, 30, 60};
    for (int f : choices) {
        wchar_t label[16];
        swprintf(label, 16, L"%d FPS", f);
        AppendMenuW(fps, MF_STRING | (s.fps == f ? MF_CHECKED : 0), kCmdFpsBase + static_cast<UINT>(f), label);
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(fps), L"Frame rate");

    if (s.videoActive) {
        HMENU fit = CreatePopupMenu();
        AppendMenuW(fit, MF_STRING | (s.videoFit == 0 ? MF_CHECKED : 0), kCmdFitCover, L"Fill (crop)");
        AppendMenuW(fit, MF_STRING | (s.videoFit == 1 ? MF_CHECKED : 0), kCmdFitContain, L"Fit (letterbox)");
        AppendMenuW(fit, MF_STRING | (s.videoFit == 2 ? MF_CHECKED : 0), kCmdFitStretch, L"Stretch");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(fit), L"Video scaling");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdPause, s.paused ? L"Resume" : L"Pause");
    AppendMenuW(menu, MF_STRING | (s.pauseOnBattery ? MF_CHECKED : 0), kCmdPauseOnBattery, L"Pause on battery");
    AppendMenuW(menu, MF_STRING | (s.pauseOnMaximized ? MF_CHECKED : 0), kCmdPauseOnMaximized,
                L"Pause when a window is maximized");
    AppendMenuW(menu, MF_STRING | (s.autostart ? MF_CHECKED : 0), kCmdAutostart, L"Start with Windows");
    AppendMenuW(menu, MF_STRING, kCmdOpenSettingsFolder, L"Open settings folder");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    // Required so the menu closes when the user clicks elsewhere.
    SetForegroundWindow(owner_);
    UINT cmd = static_cast<UINT>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON |
                                                  (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN),
                                                  pt.x, pt.y, owner_, nullptr));
    PostMessageW(owner_, WM_NULL, 0, 0);
    DestroyMenu(menu);   // destroys the submenus too
    return cmd;
}

std::wstring BrowseForFile(HWND owner, bool video) {
    wchar_t file[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(_countof(file));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (video) {
        ofn.lpstrTitle = L"Choose a video wallpaper";
        ofn.lpstrFilter = L"Video files (*.mp4;*.webm;*.mkv;*.mov;*.wmv;*.m4v)\0*.mp4;*.webm;*.mkv;*.mov;*.wmv;*.m4v\0All files\0*.*\0";
    } else {
        ofn.lpstrTitle = L"Choose a shader wallpaper";
        ofn.lpstrFilter = L"Shaders (*.hlsl;*.glsl;*.frag)\0*.hlsl;*.glsl;*.frag\0All files\0*.*\0";
    }
    return GetOpenFileNameW(&ofn) ? std::wstring(file) : std::wstring();
}

}  // namespace lw
