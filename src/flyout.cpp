#include "flyout.h"

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellscalingapi.h>

#include <cmath>
#include <cstdio>

namespace mesa {

// Implemented in flyout_uia.cpp.
LRESULT FlyoutUiaGetObject(Flyout* f, HWND wnd, WPARAM wp, LPARAM lp, UiaElement** root, UiaOwner** owner);
void FlyoutUiaShutdown(HWND wnd, UiaElement** root, UiaOwner** owner);
void FlyoutUiaRaiseFocus(UiaOwner* owner, int controlId);
void FlyoutUiaRaiseToggle(UiaOwner* owner, int controlId, bool on);
void FlyoutUiaRaiseValue(UiaOwner* owner, int controlId, double oldV, double newV);
void FlyoutUiaRaiseSelected(UiaOwner* owner, int controlId);
void FlyoutUiaRaiseName(UiaOwner* owner, int controlId);

namespace {

constexpr wchar_t kFlyoutClass[] = L"MesaWallpaper_Flyout";
constexpr UINT_PTR kTimerAnim = 1;
constexpr UINT_PTR kTimerStats = 2;
constexpr UINT WM_APP_LOADTHUMBS = WM_APP + 20;
constexpr UINT WM_APP_UIA_ACTIVATE = WM_APP + 21;
constexpr UINT WM_APP_FINISHCLOSE = WM_APP + 22;

// --- Layout constants (DIPs at 96 DPI) ---
constexpr float kWidth = 360.0f;
constexpr float kPad = 16.0f;
constexpr float kGap = 16.0f;
constexpr float kInnerW = kWidth - 2 * kPad;      // 328
constexpr float kTileGap = 8.0f;
constexpr float kTileW = (kInnerW - 2 * kTileGap) / 3.0f;
constexpr float kTileH = 64.0f;
constexpr float kCardPad = 12.0f;
constexpr float kSegW = 48.0f, kSegH = 32.0f, kTrackPad = 2.0f;
constexpr float kSwitchW = 44.0f, kSwitchH = 24.0f;
constexpr float kRowH = 44.0f;
constexpr double kOpenMs = 150.0;
constexpr double kKnobMs = 120.0;
constexpr double kSegMs = 150.0;      // segmented-control pill slide
constexpr float kSlideDip = 8.0f;

// Control ids (stable: used as UI Automation runtime ids).
enum : int {
    kIdPause = 1, kIdLibrary = 2,
    kIdTile0 = 10, kIdAdd = 15,
    kIdFps0 = 20, kIdScale0 = 30,
    kIdSpeed = 40,
    kIdSwitch0 = 50,
    kIdSettings = 60, kIdExit = 61,
};
const int kFpsValues[3] = {15, 30, 60};
const int kScaleValues[3] = {50, 75, 100};
const wchar_t* const kSwitchLabels[3] = {L"Pause on battery", L"Pause for fullscreen apps", L"Start with Windows"};
const wchar_t* const kSwitchHints[3] = {L"Saves power when unplugged", L"Games, videos and maximized windows",
                                        L"Launch quietly to the tray"};

// Windows 11 DWM attributes (named locally: older SDK / MinGW headers lack them).
constexpr DWORD kDwmaDarkMode = 20;          // DWMWA_USE_IMMERSIVE_DARK_MODE
constexpr DWORD kDwmaCornerPreference = 33;  // DWMWA_WINDOW_CORNER_PREFERENCE
constexpr DWORD kDwmaSystemBackdrop = 38;    // DWMWA_SYSTEMBACKDROP_TYPE
constexpr int kDwmcpRound = 2;               // DWMWCP_ROUND
constexpr int kDwmsbtTransient = 3;          // DWMSBT_TRANSIENTWINDOW

// Segoe Fluent Icons / Segoe MDL2 Assets code points (same in both fonts).
constexpr wchar_t kGlyphPlay[] = L"\xE768";
constexpr wchar_t kGlyphPause[] = L"\xE769";
constexpr wchar_t kGlyphSettings[] = L"\xE713";
constexpr wchar_t kGlyphPower[] = L"\xE7E8";
constexpr wchar_t kGlyphAdd[] = L"\xE710";

template <class T>
void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

double Now() { return NowSeconds(); }

float EaseOut(float t) { float u = 1.0f - t; return 1.0f - u * u * u; }

// Windows "Animation effects" (Settings > Accessibility > Visual effects).
bool AnimationsEnabled() {
    BOOL on = TRUE;
    return !SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0) || on != FALSE;
}

// --- colour helpers -----------------------------------------------------------
float Channel(UINT32 rgb, int shift) { return static_cast<float>((rgb >> shift) & 0xFF) / 255.0f; }

float Linear(float c) { return c <= 0.03928f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

float Luminance(UINT32 rgb) {
    return 0.2126f * Linear(Channel(rgb, 16)) + 0.7152f * Linear(Channel(rgb, 8)) + 0.0722f * Linear(Channel(rgb, 0));
}

float Contrast(UINT32 a, UINT32 b) {
    float la = Luminance(a), lb = Luminance(b);
    if (la < lb) { float t = la; la = lb; lb = t; }
    return (la + 0.05f) / (lb + 0.05f);
}

UINT32 Mix(UINT32 a, UINT32 b, float t) {
    auto ch = [&](int s) {
        float v = Channel(a, s) * (1.0f - t) + Channel(b, s) * t;
        return static_cast<UINT32>(v * 255.0f + 0.5f) << s;
    };
    return ch(16) | ch(8) | ch(0);
}

// Moves `c` toward `toward` until it reaches `ratio` contrast against `against`.
UINT32 EnsureContrast(UINT32 c, UINT32 against, UINT32 toward, float ratio) {
    for (int i = 0; i < 20 && Contrast(c, against) < ratio; ++i) c = Mix(c, toward, 0.1f);
    return c;
}

bool ReadDword(HKEY root, const wchar_t* key, const wchar_t* value, DWORD& out) {
    DWORD size = sizeof(out);
    return RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &out, &size) == ERROR_SUCCESS;
}

struct Palette {
    UINT32 neutral;          // white (dark theme) / black (light theme) for overlay fills
    UINT32 panel; float panelA;
    UINT32 solidPanel;
    float borderA;
    UINT32 text1, text2, hint;
    float btnA, btnHoverA, btnPressA;
    float cardA;
    UINT32 track; float trackA;
    UINT32 switchOff, offKnob;
    float dashA;
    float railA;
    UINT32 thumbOuter;
};

const Palette kDark = {0xFFFFFF, 0x20222C, 0.82f, 0x20222C, 0.08f, 0xF3F4F7, 0xB4B8C5, 0xA3A8B8,
                       0.10f, 0.14f, 0.07f, 0.04f, 0x000000, 0.30f, 0x8A8FA0, 0xD9DCE4, 0.25f, 0.28f, 0x454857};
// Light theme: same structure; text colours chosen for >= 4.5:1 on the light panel.
const Palette kLight = {0x000000, 0xF7F7F9, 0.85f, 0xF3F3F6, 0.10f, 0x1A1C23, 0x474C59, 0x575C6B,
                        0.06f, 0.09f, 0.04f, 0.035f, 0x000000, 0.07f, 0x6B7080, 0x5A5F6D, 0.30f, 0.30f, 0xFFFFFF};

const Palette& Pal(bool dark) { return dark ? kDark : kLight; }
constexpr UINT32 kOnAccentText = 0x0B1020;

// --- fonts ----------------------------------------------------------------------
std::wstring PickFamily(IDWriteFactory* dw, const wchar_t* preferred, const wchar_t* fallback) {
    IDWriteFontCollection* sys = nullptr;
    std::wstring result = fallback;
    if (SUCCEEDED(dw->GetSystemFontCollection(&sys, FALSE)) && sys) {
        UINT32 idx = 0;
        BOOL exists = FALSE;
        if (SUCCEEDED(sys->FindFamilyName(preferred, &idx, &exists)) && exists) result = preferred;
        sys->Release();
    }
    return result;
}

using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**);
using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

template <class T>
T Proc(const wchar_t* dll, const char* name) {
    // d2d1/dwrite are loaded only when the flyout first opens; they stay mapped
    // (shared code pages), but every object they allocate is released on close.
    HMODULE m = GetModuleHandleW(dll);
    if (!m) m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
}

}  // namespace

// =============================================================================
// Lifetime
// =============================================================================

Flyout::~Flyout() {
    if (wnd_) DestroyWindow(wnd_);
}

bool Flyout::Open(HINSTANCE inst, const RECT& anchor, bool keepOpenOnFocusLoss) {
    if (wnd_) return true;
    openRequested_ = Now();
    openLatencyMs_ = -1.0;
    firstFrameDone_ = false;
    inst_ = inst;
    keepOpenOnFocusLoss_ = keepOpenOnFocusLoss;
    hover_ = pressed_ = -1;
    focus_ = 0;
    keyboardMode_ = false;
    thumbsLoaded_ = false;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kFlyoutClass;
        if (!RegisterClassExW(&wc)) return false;
        registered = true;
    }

    // Monitor of the tray icon, its DPI, work area and taskbar edge.
    HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    work_ = mi.rcWork;
    UINT dx = 96, dy = 96;
    dpi_ = SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) ? dx : 96;
    if (mi.rcWork.bottom < mi.rcMonitor.bottom) taskbarEdge_ = ABE_BOTTOM;
    else if (mi.rcWork.top > mi.rcMonitor.top) taskbarEdge_ = ABE_TOP;
    else if (mi.rcWork.left > mi.rcMonitor.left) taskbarEdge_ = ABE_LEFT;
    else if (mi.rcWork.right < mi.rcMonitor.right) taskbarEdge_ = ABE_RIGHT;
    else {
        APPBARDATA abd{};   // auto-hide taskbar: ask the shell
        abd.cbSize = sizeof(abd);
        taskbarEdge_ = SHAppBarMessage(ABM_GETTASKBARPOS, &abd) ? static_cast<int>(abd.uEdge) : ABE_BOTTOM;
    }

    model_ = delegate_->GetFlyoutModel();
    stats_ = delegate_->GetFlyoutStats();
    for (int i = 0; i < 3; ++i) {
        const bool on = i == 0 ? model_.pauseOnBattery : (i == 1 ? model_.pauseForFullscreen : model_.autostart);
        knob_[i] = knobFrom_[i] = on ? 1.0f : 0.0f;
        knobStart_[i] = 0.0;
    }
    animate_ = AnimationsEnabled();
    for (int g = 0; g < 2; ++g) segPos_[g] = segFrom_[g] = SegmentGoal(g);
    LoadTheme();
    Layout();

    wnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kFlyoutClass, L"Mesa",
                           WS_POPUP | WS_THICKFRAME, 0, 0, 10, 10, nullptr, nullptr, inst, this);
    if (!wnd_) return false;
    ApplyWindowFrame();
    if (!CreateDeviceResources()) { DestroyWindow(wnd_); return false; }

    if (animate_) {
        anim_ = Anim::Opening;
        animStart_ = Now();
        openProgress_ = 0.0f;
        Position(kSlideDip);
    } else {
        anim_ = Anim::None;      // animations off: appear in place, fully drawn
        openProgress_ = 1.0f;
        Position(0.0f);
        PostMessageW(wnd_, WM_APP_LOADTHUMBS, 0, 0);
    }
    ShowWindow(wnd_, SW_SHOW);
    SetForegroundWindow(wnd_);
    UpdateWindow(wnd_);          // first frame right away
    if (animate_) StartAnimationTimer();
    SetTimer(wnd_, kTimerStats, 1000, nullptr);
    // Thumbnails load once the open animation has finished (see Tick), so a
    // first-time render of a thumbnail can't stall the animation.
    return true;
}

void Flyout::Close() {
    if (!wnd_ || anim_ == Anim::Closing) return;
    if (!animate_) {
        // No animation: destroy on the next message (Close can be called from
        // inside this window's own WM_ACTIVATE).
        anim_ = Anim::Closing;
        PostMessageW(wnd_, WM_APP_FINISHCLOSE, 0, 0);
        return;
    }
    anim_ = Anim::Closing;
    animStart_ = Now() - (1.0 - static_cast<double>(openProgress_)) * kOpenMs / 1000.0;
    StartAnimationTimer();
}

bool Flyout::RecentlyClosed() const { return closedAt_ > 0.0 && Now() - closedAt_ < 0.4; }

void Flyout::FinishClose() {
    if (!wnd_) return;
    HWND w = wnd_;
    DestroyWindow(w);   // WM_DESTROY releases everything
}

void Flyout::Refresh() {
    if (!wnd_) return;
    const size_t oldTiles = model_.tiles.size();
    const bool oldSwitch[3] = {model_.pauseOnBattery, model_.pauseForFullscreen, model_.autostart};
    const bool oldPaused = model_.paused;
    model_ = delegate_->GetFlyoutModel();
    const bool newSwitch[3] = {model_.pauseOnBattery, model_.pauseForFullscreen, model_.autostart};
    for (int i = 0; i < 3; ++i) {
        if (oldSwitch[i] != newSwitch[i]) {
            knobFrom_[i] = knob_[i];
            knobStart_[i] = Now();
            StartAnimationTimer();
        }
    }
    for (int g = 0; g < 2; ++g) {
        if (SegmentGoal(g) != segPos_[g]) StartSegmentAnim(g);
    }
    if (oldPaused != model_.paused) FlyoutUiaRaiseName(uiaOwner_, kIdPause);
    if (model_.tiles.size() != oldTiles) {
        Layout();
        Position(0.0f);
        SafeRelease(rt_);   // size changed: recreate the target at the new size
        for (ID2D1Bitmap*& b : thumbs_) SafeRelease(b);
        thumbs_.clear();
    }
    // Tiles may now show different wallpapers: reload their thumbnails.
    thumbsLoaded_ = false;
    PostMessageW(wnd_, WM_APP_LOADTHUMBS, 0, 0);
    Invalidate();
}

// =============================================================================
// Window / DWM
// =============================================================================

void Flyout::ApplyWindowFrame() {
    // Extend the DWM frame over the whole window so per-pixel alpha (and the
    // system backdrop) shows through wherever we draw transparent pixels.
    MARGINS m = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(wnd_, &m);
    BOOL dark = dark_ ? TRUE : FALSE;
    DwmSetWindowAttribute(wnd_, kDwmaDarkMode, &dark, sizeof(dark));
    int corner = kDwmcpRound;
    const bool rounded = SUCCEEDED(DwmSetWindowAttribute(wnd_, kDwmaCornerPreference, &corner, sizeof(corner)));
    int backdrop = kDwmsbtTransient;
    backdrop_ = rounded && SUCCEEDED(DwmSetWindowAttribute(wnd_, kDwmaSystemBackdrop, &backdrop, sizeof(backdrop)));
}

void Flyout::Position(float slideOffsetDip) {
    const float s = static_cast<float>(dpi_) / 96.0f;
    const int w = static_cast<int>(std::ceil(kWidth * s));
    const int h = static_cast<int>(std::ceil(heightDip_ * s));
    const int margin = static_cast<int>(std::lround(16.0f * s));
    const int slide = static_cast<int>(std::lround(slideOffsetDip * s));
    int x = work_.right - margin - w;
    int y = work_.bottom - margin - h;
    // Anchor next to the taskbar and slide in away from it.
    switch (taskbarEdge_) {
        case ABE_TOP: y = work_.top + margin - slide; break;
        case ABE_LEFT: x = work_.left + margin - slide; break;
        case ABE_RIGHT: x = work_.right - margin - w + slide; break;
        default: y += slide; break;
    }
    SetWindowPos(wnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
}

RECT Flyout::WindowScreenRect() const {
    RECT r{};
    if (wnd_) GetWindowRect(wnd_, &r);
    return r;
}

RECT Flyout::ControlScreenRect(const Control& c) const {
    const float s = static_cast<float>(dpi_) / 96.0f;
    RECT w = WindowScreenRect();
    RECT r;
    r.left = w.left + static_cast<LONG>(c.x * s);
    r.top = w.top + static_cast<LONG>(c.y * s);
    r.right = w.left + static_cast<LONG>((c.x + c.w) * s);
    r.bottom = w.top + static_cast<LONG>((c.y + c.h) * s);
    return r;
}

// =============================================================================
// Theme
// =============================================================================

void Flyout::LoadTheme() {
    DWORD light = 0;
    dark_ = !(ReadDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                        L"AppsUseLightTheme", light) && light != 0);
    // Windows accent: AccentPalette holds light->dark shades; Windows itself uses
    // a light shade on dark surfaces. Fallback: DWM accent, then #7FB2FF.
    UINT32 accent = 0x7FB2FF;
    BYTE palette[32];
    DWORD size = sizeof(palette);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                     L"AccentPalette", RRF_RT_REG_BINARY, nullptr, palette, &size) == ERROR_SUCCESS && size >= 32) {
        const int idx = dark_ ? 1 : 2;   // Light2 on dark, Light3 on light
        accent = (static_cast<UINT32>(palette[idx * 4]) << 16) | (static_cast<UINT32>(palette[idx * 4 + 1]) << 8) |
                 palette[idx * 4 + 2];
    } else {
        DWORD abgr = 0;
        if (ReadDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", abgr)) {
            accent = ((abgr & 0xFF) << 16) | (abgr & 0xFF00) | ((abgr >> 16) & 0xFF);
        }
    }
    // Text on the accent is #0B1020: lighten the accent until that reads at 4.5:1.
    accent_ = EnsureContrast(accent, kOnAccentText, 0xFFFFFF, 4.6f);
    accentHover_ = Mix(accent_, 0xFFFFFF, 0.12f);
    accentPressed_ = EnsureContrast(Mix(accent_, 0x000000, 0.08f), kOnAccentText, 0xFFFFFF, 4.5f);
}

// =============================================================================
// Layout
// =============================================================================

void Flyout::Layout() {
    controls_.clear();
    auto add = [&](Kind k, int id, float x, float y, float w, float h, int group = kGroupNone, int value = 0) {
        Control c{k, id, x, y, w, h, group, value, true};
        controls_.push_back(c);
    };
    float y = kPad;
    // 1. Header: pause/play button on the right.
    add(Kind::PauseButton, kIdPause, kWidth - kPad - 44.0f, y, 44.0f, 44.0f);
    y += 44.0f + kGap;

    // 2. Wallpapers: label row ("Library" link with a 36 px touch target), grid.
    add(Kind::Link, kIdLibrary, kWidth - kPad - 64.0f, y - 8.0f, 64.0f, 36.0f);
    y += 20.0f + 8.0f;
    const int count = static_cast<int>(model_.tiles.size()) + 1;
    for (int i = 0; i < count; ++i) {
        const float tx = kPad + static_cast<float>(i % 3) * (kTileW + kTileGap);
        const float ty = y + static_cast<float>(i / 3) * (kTileH + kTileGap);
        if (i < count - 1) add(Kind::Tile, kIdTile0 + i, tx, ty, kTileW, kTileH, kGroupTiles, i);
        else add(Kind::AddTile, kIdAdd, tx, ty, kTileW, kTileH, kGroupTiles, -1);
    }
    const int rows = (count + 2) / 3;
    y += static_cast<float>(rows) * kTileH + static_cast<float>(rows - 1) * kTileGap + kGap;

    // 3. Quick controls card.
    const float cardX = kPad + kCardPad, cardW = kInnerW - 2 * kCardPad;
    float cy = y + kCardPad;
    const float trackW = 3 * kSegW + 2 * kTrackPad;
    for (int g = 0; g < 2; ++g) {
        for (int i = 0; i < 3; ++i) {
            add(Kind::Segment, (g == 0 ? kIdFps0 : kIdScale0) + i,
                cardX + cardW - trackW + kTrackPad + static_cast<float>(i) * kSegW, cy + kTrackPad, kSegW, kSegH,
                g == 0 ? kGroupFps : kGroupScale, g == 0 ? kFpsValues[i] : kScaleValues[i]);
        }
        cy += kSegH + 2 * kTrackPad + 12.0f;
    }
    cy += 20.0f + 8.0f;   // "Speed" label row
    add(Kind::Slider, kIdSpeed, cardX, cy - 8.0f, cardW, 36.0f);
    cy += 20.0f + kCardPad;
    y = cy + kGap;

    // 4. Switch rows (whole row is the touch target).
    for (int i = 0; i < 3; ++i) add(Kind::Switch, kIdSwitch0 + i, kPad, y + static_cast<float>(i) * kRowH, kInnerW, kRowH,
                                    kGroupNone, i);
    y += 3 * kRowH + kGap;

    // 5. Footer: divider, 12 px, then the stats + two icon buttons.
    y += 1.0f + 12.0f;
    add(Kind::IconButton, kIdSettings, kWidth - kPad - 36.0f - 4.0f - 36.0f, y, 36.0f, 36.0f);
    add(Kind::IconButton, kIdExit, kWidth - kPad - 36.0f, y, 36.0f, 36.0f);
    y += 36.0f + kPad;
    heightDip_ = y;
}

// =============================================================================
// Device resources
// =============================================================================

bool Flyout::CreateDeviceResources() {
    if (!d2d_) {
        auto create = Proc<D2D1CreateFactoryFn>(L"d2d1.dll", "D2D1CreateFactory");
        if (!create || FAILED(create(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                                     reinterpret_cast<void**>(&d2d_)))) {
            return false;
        }
    }
    if (!dwrite_) {
        auto create = Proc<DWriteCreateFactoryFn>(L"dwrite.dll", "DWriteCreateFactory");
        if (!create || FAILED(create(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(&dwrite_)))) {
            return false;
        }
        if (!CreateTextFormats()) return false;
    }
    if (!rt_) {
        RECT rc;
        GetClientRect(wnd_, &rc);
        const float fdpi = static_cast<float>(dpi_);
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), fdpi, fdpi);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hprops = D2D1::HwndRenderTargetProperties(
            wnd_, D2D1::SizeU(static_cast<UINT32>(rc.right), static_cast<UINT32>(rc.bottom)));
        if (FAILED(d2d_->CreateHwndRenderTarget(props, hprops, &rt_))) return false;
        rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);   // ClearType needs opaque targets
        SafeRelease(brush_);
        rt_->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), &brush_);
        if (!dashed_) {
            const float dashes[2] = {3.0f, 3.0f};
            d2d_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                                D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.0f,
                                                                D2D1_DASH_STYLE_CUSTOM, 0.0f),
                                    dashes, 2, &dashed_);
        }
        // Bitmaps belong to the old target: rebuild them from the cached pixels.
        for (ID2D1Bitmap*& b : thumbs_) SafeRelease(b);
        thumbs_.clear();
        if (thumbsLoaded_) PaintThumbnails();
    }
    return brush_ != nullptr;
}

bool Flyout::CreateTextFormats() {
    const std::wstring text = PickFamily(dwrite_, L"Segoe UI Variable Text", L"Segoe UI");
    const std::wstring icons = PickFamily(dwrite_, L"Segoe Fluent Icons", L"Segoe MDL2 Assets");
    auto make = [&](const std::wstring& family, float size, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out) {
        if (FAILED(dwrite_->CreateTextFormat(family.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", out))) {
            return false;
        }
        (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        IDWriteInlineObject* ellipsis = nullptr;
        if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(*out, &ellipsis))) {
            (*out)->SetTrimming(&trim, ellipsis);
            ellipsis->Release();
        }
        return true;
    };
    const bool ok =
        make(text, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmtTitle_) &&
        make(text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtSub_) &&
        make(text, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmtLabel_) &&
        make(text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtLink_) &&
        make(text, 11.0f, DWRITE_FONT_WEIGHT_MEDIUM, &fmtTile_) &&
        make(text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtSeg_) &&
        make(text, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmtSegBold_) &&
        make(text, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtRow_) &&
        make(text, 11.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtHint_) &&
        make(icons, 16.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtIcon_) &&
        make(icons, 14.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmtIconSmall_);
    if (!ok) return false;
    fmtIcon_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fmtIconSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (SUCCEEDED(dwrite_->CreateTypography(&tabular_))) {
        DWRITE_FONT_FEATURE f{DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1};
        tabular_->AddFontFeature(f);
    }
    return true;
}

void Flyout::ReleaseDeviceResources() {
    for (ID2D1Bitmap*& b : thumbs_) SafeRelease(b);
    thumbs_.clear();
    thumbPixels_.clear();
    thumbPixels_.shrink_to_fit();
    SafeRelease(brush_);
    SafeRelease(rt_);
    SafeRelease(dashed_);
    IDWriteTextFormat** fmts[] = {&fmtTitle_, &fmtSub_, &fmtLabel_, &fmtLink_, &fmtTile_, &fmtSeg_,
                                  &fmtSegBold_, &fmtRow_, &fmtHint_, &fmtIcon_, &fmtIconSmall_};
    for (IDWriteTextFormat** f : fmts) SafeRelease(*f);
    SafeRelease(tabular_);
    SafeRelease(dwrite_);
    SafeRelease(d2d_);
}

void Flyout::LoadThumbnails() {
    if (!wnd_ || thumbsLoaded_) return;
    const float s = static_cast<float>(dpi_) / 96.0f;
    thumbW_ = static_cast<UINT>(std::ceil(kTileW * s));
    thumbH_ = static_cast<UINT>(std::ceil(kTileH * s));
    thumbPixels_.assign(model_.tiles.size(), std::vector<uint8_t>());
    for (size_t i = 0; i < model_.tiles.size(); ++i) {
        if (!delegate_->GetThumbnail(static_cast<int>(i), thumbW_, thumbH_, thumbPixels_[i])) thumbPixels_[i].clear();
        if (!wnd_) return;   // closed meanwhile
    }
    thumbsLoaded_ = true;
    for (ID2D1Bitmap*& b : thumbs_) SafeRelease(b);
    thumbs_.clear();
    PaintThumbnails();
    Invalidate();
}

void Flyout::PaintThumbnails() {
    // (Re)creates D2D bitmaps from cached pixels for the current target.
    if (!rt_) return;
    thumbs_.assign(thumbPixels_.size(), nullptr);
    const float fdpi = static_cast<float>(dpi_);
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), fdpi, fdpi);
    for (size_t i = 0; i < thumbPixels_.size(); ++i) {
        const std::vector<uint8_t>& px = thumbPixels_[i];
        if (px.size() != static_cast<size_t>(thumbW_) * thumbH_ * 4) continue;
        rt_->CreateBitmap(D2D1::SizeU(thumbW_, thumbH_), px.data(), thumbW_ * 4, bp, &thumbs_[i]);
    }
}

// =============================================================================
// Painting
// =============================================================================

void Flyout::Invalidate() {
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
}

void Flyout::Paint() {
    if (!wnd_ || !CreateDeviceResources()) return;
    const Palette& p = Pal(dark_);
    const float alpha = EaseOut(openProgress_);
    auto color = [&](UINT32 rgb, float a) { brush_->SetColor(D2D1::ColorF(rgb, a * alpha)); return brush_; };
    auto rr = [](float x, float y, float w, float h, float r) {
        return D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r);
    };
    auto text = [&](const wchar_t* s, IDWriteTextFormat* f, float x, float y, float w, float h, UINT32 rgb, float a,
                    DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        f->SetTextAlignment(align);
        rt_->DrawText(s, static_cast<UINT32>(wcslen(s)), f, D2D1::RectF(x, y, x + w, y + h), color(rgb, a));
    };
    auto stateIndex = [&](int i) { return i == pressed_ && i == hover_ ? 2 : (i == hover_ ? 1 : 0); };

    rt_->BeginDraw();
    rt_->Clear(D2D1::ColorF(0, 0.0f));
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    // ---- panel ------------------------------------------------------------------
    if (backdrop_) {
        // Acrylic below; DWM clips the window to its rounded shape.
        rt_->FillRectangle(D2D1::RectF(0, 0, kWidth, heightDip_), color(p.panel, p.panelA));
        rt_->DrawRoundedRectangle(rr(0.5f, 0.5f, kWidth - 1.0f, heightDip_ - 1.0f, 8.0f),
                                  color(p.neutral, p.borderA), 1.0f);
    } else {
        // Windows 10 (or 11 without backdrops): solid panel, 12 px corners drawn here.
        rt_->FillRoundedRectangle(rr(0, 0, kWidth, heightDip_, 12.0f), color(p.solidPanel, 1.0f));
        rt_->DrawRoundedRectangle(rr(0.5f, 0.5f, kWidth - 1.0f, heightDip_ - 1.0f, 11.5f),
                                  color(p.neutral, p.borderA), 1.0f);
    }

    for (size_t idx = 0; idx < controls_.size(); ++idx) {
        const Control& c = controls_[idx];
        const int i = static_cast<int>(idx);
        const int st = stateIndex(i);
        switch (c.kind) {
            case Kind::PauseButton: {
                // ---- header (drawn with the pause button) ----
                const float hy = c.y;
                rt_->FillRoundedRectangle(rr(kPad, hy + 4.0f, 36.0f, 36.0f, 9.0f), color(accent_, 1.0f));
                // Wave glyph: two smooth strokes.
                ID2D1PathGeometry* geo = nullptr;
                if (SUCCEEDED(d2d_->CreatePathGeometry(&geo))) {
                    ID2D1GeometrySink* sink = nullptr;
                    if (SUCCEEDED(geo->Open(&sink))) {
                        for (int k = 0; k < 2; ++k) {
                            const float by = hy + 18.0f + static_cast<float>(k) * 8.0f;
                            sink->BeginFigure(D2D1::Point2F(kPad + 8.0f, by), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(kPad + 13.0f, by - 6.0f),
                                                                D2D1::Point2F(kPad + 17.0f, by - 6.0f),
                                                                D2D1::Point2F(kPad + 18.0f, by)));
                            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(kPad + 19.0f, by + 6.0f),
                                                                D2D1::Point2F(kPad + 23.0f, by + 6.0f),
                                                                D2D1::Point2F(kPad + 28.0f, by)));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        }
                        sink->Close();
                        sink->Release();
                    }
                    rt_->DrawGeometry(geo, color(kOnAccentText, 1.0f), 2.0f);
                    geo->Release();
                }
                const float tx = kPad + 36.0f + 12.0f, tw = c.x - 12.0f - tx;
                text(L"Mesa", fmtTitle_, tx, hy + 4.0f, tw, 20.0f, p.text1, 1.0f);
                std::wstring sub = model_.wallpaperName + (model_.paused || model_.autoPaused ? L" \x00B7 Paused" : L" \x00B7 Running");
                text(sub.c_str(), fmtSub_, tx, hy + 24.0f, tw, 16.0f, p.text2, 1.0f);
                // Round pause / play button.
                const D2D1_ELLIPSE e = D2D1::Ellipse(D2D1::Point2F(c.x + 22.0f, c.y + 22.0f), 22.0f, 22.0f);
                if (model_.paused) {
                    rt_->FillEllipse(e, color(st == 2 ? accentPressed_ : (st == 1 ? accentHover_ : accent_), 1.0f));
                    text(kGlyphPlay, fmtIcon_, c.x, c.y, 44.0f, 44.0f, kOnAccentText, 1.0f, DWRITE_TEXT_ALIGNMENT_CENTER);
                } else {
                    rt_->FillEllipse(e, color(p.neutral, st == 2 ? p.btnPressA : (st == 1 ? p.btnHoverA : p.btnA)));
                    text(kGlyphPause, fmtIcon_, c.x, c.y, 44.0f, 44.0f, p.text1, 1.0f, DWRITE_TEXT_ALIGNMENT_CENTER);
                }
                break;
            }
            case Kind::Link: {
                const float ly = c.y + 8.0f;
                text(L"Wallpapers", fmtLabel_, kPad, ly, 200.0f, 20.0f, p.text2, 1.0f);
                const UINT32 linkColor = EnsureContrast(st ? accentHover_ : accent_, dark_ ? p.panel : p.solidPanel,
                                                        dark_ ? 0xFFFFFF : 0x000000, 4.5f);
                text(L"Library", fmtLink_, c.x, ly, c.w, 20.0f, linkColor, 1.0f, DWRITE_TEXT_ALIGNMENT_TRAILING);
                break;
            }
            case Kind::Tile: {
                const D2D1_ROUNDED_RECT r = rr(c.x, c.y, c.w, c.h, 8.0f);
                ID2D1Bitmap* bmp = static_cast<size_t>(c.value) < thumbs_.size() ? thumbs_[static_cast<size_t>(c.value)] : nullptr;
                ID2D1BitmapBrush* bb = nullptr;
                if (bmp && SUCCEEDED(rt_->CreateBitmapBrush(bmp, &bb))) {
                    bb->SetTransform(D2D1::Matrix3x2F::Translation(c.x, c.y));
                    bb->SetOpacity(alpha);
                    rt_->FillRoundedRectangle(r, bb);
                    bb->Release();
                } else {
                    rt_->FillRoundedRectangle(r, color(p.neutral, 0.08f));   // placeholder until loaded
                }
                if (st == 1) rt_->FillRoundedRectangle(r, color(0xFFFFFF, 0.10f));
                if (st == 2) rt_->FillRoundedRectangle(r, color(0x000000, 0.15f));
                const FlyoutModel::Tile& t = model_.tiles[static_cast<size_t>(c.value)];
                // Name: 11 px medium white with a dark shadow, bottom-left.
                text(t.name.c_str(), fmtTile_, c.x + 8.0f, c.y + c.h - 22.0f + 1.0f, c.w - 14.0f, 18.0f, 0x000000, 0.75f);
                text(t.name.c_str(), fmtTile_, c.x + 7.0f, c.y + c.h - 22.0f, c.w - 14.0f, 18.0f, 0xFFFFFF, 1.0f);
                if (t.selected) rt_->DrawRoundedRectangle(rr(c.x + 1.0f, c.y + 1.0f, c.w - 2.0f, c.h - 2.0f, 7.0f),
                                                          color(accent_, 1.0f), 2.0f);
                break;
            }
            case Kind::AddTile: {
                const D2D1_ROUNDED_RECT r = rr(c.x + 0.5f, c.y + 0.5f, c.w - 1.0f, c.h - 1.0f, 8.0f);
                if (st) rt_->FillRoundedRectangle(r, color(p.neutral, st == 2 ? 0.03f : 0.06f));
                rt_->DrawRoundedRectangle(r, color(p.neutral, p.dashA), 1.0f, dashed_);
                text(kGlyphAdd, fmtIcon_, c.x, c.y, c.w, c.h, p.text2, 1.0f, DWRITE_TEXT_ALIGNMENT_CENTER);
                break;
            }
            case Kind::Segment: {
                // The whole control is drawn once, at its first segment.
                const bool first = c.id == kIdFps0 || c.id == kIdScale0;
                if (!first) break;
                const int g = c.group == kGroupFps ? 0 : 1;
                if (g == 0) {
                    const float cardTop = c.y - kTrackPad - kCardPad;
                    const float cardH = (kSegH + 2 * kTrackPad) * 2 + 12.0f * 2 + 20.0f + 8.0f + 20.0f + 2 * kCardPad;
                    rt_->FillRoundedRectangle(rr(kPad, cardTop, kInnerW, cardH, 8.0f), color(p.neutral, p.cardA));
                }
                const float trackX = c.x - kTrackPad, trackY = c.y - kTrackPad;
                const float trackW = 3 * kSegW + 2 * kTrackPad, trackH = kSegH + 2 * kTrackPad;
                text(g == 0 ? L"Frame rate" : L"Render scale", fmtRow_, kPad + kCardPad, trackY, 140.0f, trackH, p.text1, 1.0f);
                rt_->FillRoundedRectangle(rr(trackX, trackY, trackW, trackH, 6.0f), color(p.track, p.trackA));
                // Hairline edge so the track reads on any acrylic tint.
                rt_->DrawRoundedRectangle(rr(trackX + 0.5f, trackY + 0.5f, trackW - 1.0f, trackH - 1.0f, 5.5f),
                                          color(p.neutral, 0.06f), 1.0f);
                wchar_t labels[3][16];
                int selState = 0;
                for (int k = 0; k < 3; ++k) {
                    const Control& sc = controls_[idx + static_cast<size_t>(k)];
                    if (c.group == kGroupFps) swprintf(labels[k], 16, L"%d", sc.value);
                    else swprintf(labels[k], 16, L"%d%%", sc.value);
                    const int sst = stateIndex(i + k);
                    if (IsSelected(sc)) { selState = sst; continue; }
                    // Unselected: hover lifts the text and adds a faint wash.
                    if (sst) rt_->FillRoundedRectangle(rr(sc.x, sc.y, sc.w, sc.h, 5.0f),
                                                       color(p.neutral, sst == 2 ? 0.03f : 0.06f));
                    text(labels[k], fmtSeg_, sc.x, sc.y, sc.w, sc.h, sst ? p.text1 : p.text2, 1.0f,
                         DWRITE_TEXT_ALIGNMENT_CENTER);
                }
                if (segPos_[g] >= 0.0f) {
                    // Sliding pill; the dark labels are drawn clipped to it, so the
                    // text colour flips exactly at the pill's edge while it moves.
                    const float px = c.x + segPos_[g] * kSegW;
                    rt_->FillRoundedRectangle(rr(px, c.y, kSegW, kSegH, 5.0f),
                                              color(selState == 2 ? accentPressed_ : (selState == 1 ? accentHover_ : accent_), 1.0f));
                    rt_->PushAxisAlignedClip(D2D1::RectF(px, c.y, px + kSegW, c.y + kSegH), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    for (int k = 0; k < 3; ++k) {
                        const Control& sc = controls_[idx + static_cast<size_t>(k)];
                        text(labels[k], fmtSegBold_, sc.x, sc.y, sc.w, sc.h, kOnAccentText, 1.0f, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                    rt_->PopAxisAlignedClip();
                }
                break;
            }
            case Kind::Slider: {
                const float ly = c.y + 8.0f - 28.0f;   // label row sits above the slider row
                text(L"Speed", fmtRow_, c.x, ly, 150.0f, 20.0f, p.text1, 1.0f);
                wchar_t v[16];
                swprintf(v, 16, L"%.2f\x00D7", model_.speed);
                text(v, fmtSub_, c.x + c.w - 80.0f, ly, 80.0f, 20.0f, p.text2, 1.0f, DWRITE_TEXT_ALIGNMENT_TRAILING);
                const float cyc = c.y + 18.0f;
                const float t = static_cast<float>((model_.speed - 0.25) / 1.75);
                const float knobR = 9.0f;
                const float x0 = c.x + knobR, x1 = c.x + c.w - knobR;
                const float kx = x0 + (x1 - x0) * t;
                rt_->FillRoundedRectangle(rr(x0, cyc - 2.0f, x1 - x0, 4.0f, 2.0f), color(p.neutral, p.railA));
                rt_->FillRoundedRectangle(rr(x0, cyc - 2.0f, kx - x0, 4.0f, 2.0f), color(accent_, 1.0f));
                // Ring thumb: panel-coloured centre, accent ring. Hover adds a soft
                // halo; pressed/dragging thickens the ring.
                const bool down = st == 2 || draggingSlider_;
                if (st == 1 || down) {
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cyc), knobR + 4.0f, knobR + 4.0f),
                                     color(accent_, down ? 0.22f : 0.14f));
                }
                const float ring = down ? 3.0f : 2.0f;
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cyc), knobR - 1.0f, knobR - 1.0f), color(p.solidPanel, 1.0f));
                rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cyc), knobR - ring / 2.0f, knobR - ring / 2.0f),
                                 color(accent_, 1.0f), ring);
                break;
            }
            case Kind::Switch: {
                const int k = c.value;
                // Whole row is the target: soft row highlight on hover/press.
                if (st) rt_->FillRoundedRectangle(rr(c.x - 6.0f, c.y, c.w + 12.0f, c.h, 6.0f),
                                                  color(p.neutral, st == 2 ? 0.03f : 0.05f));
                text(kSwitchLabels[k], fmtRow_, c.x, c.y + 5.0f, c.w - kSwitchW - 12.0f, 18.0f, p.text1, 1.0f);
                text(kSwitchHints[k], fmtHint_, c.x, c.y + 23.0f, c.w - kSwitchW - 12.0f, 16.0f, p.hint, 1.0f);
                const float sx = c.x + c.w - kSwitchW, sy = c.y + (c.h - kSwitchH) / 2.0f;
                const float kv = knob_[k];
                const D2D1_ROUNDED_RECT track = rr(sx, sy, kSwitchW, kSwitchH, kSwitchH / 2.0f);
                // Off look fades out while the on look fades in (120 ms).
                if (kv < 1.0f) {
                    rt_->DrawRoundedRectangle(rr(sx + 0.5f, sy + 0.5f, kSwitchW - 1.0f, kSwitchH - 1.0f, kSwitchH / 2.0f - 0.5f),
                                              color(p.switchOff, 1.0f - kv), 1.0f);
                }
                if (kv > 0.0f) {
                    rt_->FillRoundedRectangle(track, color(st == 2 ? accentPressed_ : (st == 1 ? accentHover_ : accent_), kv));
                }
                const float d = 12.0f + 2.0f * kv;
                const float kx = sx + 12.0f + (kSwitchW - 24.0f) * kv;
                const UINT32 knobColor = Mix(p.offKnob, kOnAccentText, kv);
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, sy + kSwitchH / 2.0f), d / 2.0f, d / 2.0f),
                                 color(knobColor, 1.0f));
                break;
            }
            case Kind::IconButton: {
                if (c.id == kIdSettings) {
                    // Divider + stats live with the first footer button.
                    const float dy = c.y - 12.0f - 1.0f;
                    rt_->FillRectangle(D2D1::RectF(kPad, dy, kWidth - kPad, dy + 1.0f), color(p.neutral, 0.08f));
                    wchar_t s[64];
                    swprintf(s, 64, L"%.0f fps  \x00B7  %.1f%% CPU  \x00B7  %.0f MB", stats_.fps, stats_.cpuPercent, stats_.memoryMB);
                    IDWriteTextLayout* layout = nullptr;
                    fmtSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    if (SUCCEEDED(dwrite_->CreateTextLayout(s, static_cast<UINT32>(wcslen(s)), fmtSub_, 220.0f, 36.0f, &layout))) {
                        if (tabular_) layout->SetTypography(tabular_, DWRITE_TEXT_RANGE{0, static_cast<UINT32>(wcslen(s))});
                        rt_->DrawTextLayout(D2D1::Point2F(kPad, c.y), layout, color(p.text2, 1.0f));
                        layout->Release();
                    }
                }
                if (st) rt_->FillRoundedRectangle(rr(c.x, c.y, c.w, c.h, 6.0f), color(p.neutral, st == 2 ? 0.05f : 0.09f));
                text(c.id == kIdSettings ? kGlyphSettings : kGlyphPower, fmtIconSmall_, c.x, c.y, c.w, c.h, p.text1, 1.0f,
                     DWRITE_TEXT_ALIGNMENT_CENTER);
                break;
            }
            default:
                break;
        }
    }

    // Keyboard focus ring: 2 px, accent colour, just outside the control.
    if (keyboardMode_ && focus_ >= 0 && focus_ < static_cast<int>(controls_.size())) {
        const Control& c = controls_[static_cast<size_t>(focus_)];
        float radius = 6.0f;
        if (c.kind == Kind::PauseButton) radius = 24.0f;
        else if (c.kind == Kind::Tile || c.kind == Kind::AddTile || c.kind == Kind::Switch) radius = 10.0f;
        const float ex = c.kind == Kind::Switch ? 8.0f : 2.0f;
        rt_->DrawRoundedRectangle(rr(c.x - ex, c.y - 2.0f, c.w + 2 * ex, c.h + 4.0f, radius), color(accent_, 1.0f), 2.0f);
    }

    HRESULT hr = rt_->EndDraw();
    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        for (ID2D1Bitmap*& b : thumbs_) SafeRelease(b);
        thumbs_.clear();
        SafeRelease(brush_);
        SafeRelease(rt_);
        Invalidate();
    } else if (!firstFrameDone_) {
        firstFrameDone_ = true;
        openLatencyMs_ = (Now() - openRequested_) * 1000.0;
    }
}

// =============================================================================
// Animation
// =============================================================================

void Flyout::StartAnimationTimer() {
    if (timerRunning_ || !wnd_) return;
    timerRunning_ = true;
    SetTimer(wnd_, kTimerAnim, 10, nullptr);   // only while something animates
}

float Flyout::SegmentGoal(int g) const {
    const int* values = g == 0 ? kFpsValues : kScaleValues;
    const int current = g == 0 ? model_.fps : model_.renderScalePercent;
    for (int k = 0; k < 3; ++k) {
        if (values[k] == current) return static_cast<float>(k);
    }
    return -1.0f;
}

void Flyout::StartSegmentAnim(int g) {
    segFrom_[g] = segPos_[g];
    segStart_[g] = Now();
    StartAnimationTimer();
}

void Flyout::Tick() {
    const double now = Now();
    bool active = false;
    if (anim_ != Anim::None) {
        float t = static_cast<float>((now - animStart_) * 1000.0 / kOpenMs);
        if (t > 1.0f) t = 1.0f;
        openProgress_ = anim_ == Anim::Opening ? t : 1.0f - t;
        Position(kSlideDip * (1.0f - EaseOut(openProgress_)));
        if (t >= 1.0f) {
            if (anim_ == Anim::Closing) { anim_ = Anim::None; FinishClose(); return; }
            anim_ = Anim::None;
            if (!thumbsLoaded_) PostMessageW(wnd_, WM_APP_LOADTHUMBS, 0, 0);
        } else {
            active = true;
        }
    }
    const bool target[3] = {model_.pauseOnBattery, model_.pauseForFullscreen, model_.autostart};
    for (int i = 0; i < 3; ++i) {
        const float goal = target[i] ? 1.0f : 0.0f;
        if (knob_[i] == goal) continue;
        float t = static_cast<float>((now - knobStart_[i]) * 1000.0 / kKnobMs);
        if (t >= 1.0f || !animate_) knob_[i] = goal;
        else { knob_[i] = knobFrom_[i] + (goal - knobFrom_[i]) * EaseOut(t); active = true; }
    }
    for (int g = 0; g < 2; ++g) {
        const float goal = SegmentGoal(g);
        if (segPos_[g] == goal) continue;
        const float t = static_cast<float>((now - segStart_[g]) * 1000.0 / kSegMs);
        // Nothing selected on one side (e.g. 24 FPS from the menu): no slide.
        if (t >= 1.0f || !animate_ || goal < 0.0f || segFrom_[g] < 0.0f) segPos_[g] = goal;
        else { segPos_[g] = segFrom_[g] + (goal - segFrom_[g]) * EaseOut(t); active = true; }
    }
    Invalidate();
    if (!active) {
        KillTimer(wnd_, kTimerAnim);
        timerRunning_ = false;
    }
}

// =============================================================================
// Model queries (also used by UI Automation)
// =============================================================================

bool Flyout::IsSelected(const Control& c) const {
    switch (c.group) {
        case kGroupFps: return model_.fps == c.value;
        case kGroupScale: return model_.renderScalePercent == c.value;
        case kGroupTiles:
            return c.kind == Kind::Tile && static_cast<size_t>(c.value) < model_.tiles.size() &&
                   model_.tiles[static_cast<size_t>(c.value)].selected;
        default: return false;
    }
}

bool Flyout::IsToggledOn(const Control& c) const {
    if (c.kind != Kind::Switch) return false;
    return c.value == 0 ? model_.pauseOnBattery : (c.value == 1 ? model_.pauseForFullscreen : model_.autostart);
}

const wchar_t* Flyout::GroupName(int group) {
    switch (group) {
        case kGroupTiles: return L"Wallpapers";
        case kGroupFps: return L"Frame rate";
        case kGroupScale: return L"Render scale";
        default: return L"";
    }
}

std::wstring Flyout::AccessibleName(const Control& c) const {
    wchar_t buf[64];
    switch (c.kind) {
        case Kind::PauseButton: return model_.paused ? L"Resume wallpaper" : L"Pause wallpaper";
        case Kind::Link: return L"Wallpaper library";
        case Kind::Tile:
            return static_cast<size_t>(c.value) < model_.tiles.size() ? model_.tiles[static_cast<size_t>(c.value)].name : L"";
        case Kind::AddTile: return L"Add wallpaper";
        case Kind::Segment:
            if (c.group == kGroupFps) swprintf(buf, 64, L"%d frames per second", c.value);
            else swprintf(buf, 64, L"%d percent", c.value);
            return buf;
        case Kind::Slider: return L"Speed";
        case Kind::Switch: return kSwitchLabels[c.value];
        case Kind::IconButton: return c.id == kIdSettings ? L"Settings" : L"Exit Mesa";
        default: return L"";
    }
}

// =============================================================================
// Input
// =============================================================================

int Flyout::HitTest(float x, float y) const {
    for (size_t i = 0; i < controls_.size(); ++i) {
        const Control& c = controls_[i];
        if (x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h) return static_cast<int>(i);
    }
    return -1;
}

void Flyout::SetFocus(int index, bool fromKeyboard) {
    if (fromKeyboard) keyboardMode_ = true;
    if (index == focus_) { Invalidate(); return; }
    focus_ = index;
    RaiseFocusEvent();
    Invalidate();
}

void Flyout::RaiseFocusEvent() {
    if (focus_ >= 0 && focus_ < static_cast<int>(controls_.size())) {
        FlyoutUiaRaiseFocus(uiaOwner_, controls_[static_cast<size_t>(focus_)].id);
    }
}

void Flyout::MoveFocus(int dir) {
    // Tab order = control order; in a segmented control only the selected
    // segment is a tab stop (arrows move inside it).
    const int n = static_cast<int>(controls_.size());
    if (n == 0) return;
    if (!keyboardMode_) { SetFocus(focus_ < 0 ? 0 : focus_, true); return; }
    int i = focus_;
    for (int step = 0; step < n; ++step) {
        i = (i + dir + n) % n;
        const Control& c = controls_[static_cast<size_t>(i)];
        if (c.kind == Kind::Segment && !IsSelected(c)) continue;
        SetFocus(i, true);
        return;
    }
}

void Flyout::ArrowInGroup(int dir) {
    if (focus_ < 0) return;
    const Control c = controls_[static_cast<size_t>(focus_)];
    if (c.kind == Kind::Segment) {
        const int base = c.group == kGroupFps ? kIdFps0 : kIdScale0;
        int pos = c.id - base + dir;
        if (pos < 0 || pos > 2) return;
        for (size_t i = 0; i < controls_.size(); ++i) {
            if (controls_[i].id == base + pos) { SetFocus(static_cast<int>(i), true); ActivateControl(static_cast<int>(i)); }
        }
    } else if (c.kind == Kind::Slider) {
        SetSpeedFromUia(model_.speed + 0.25 * dir);
    }
}

void Flyout::HandleKey(WPARAM key) {
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const Control* c = focus_ >= 0 && focus_ < static_cast<int>(controls_.size()) ? &controls_[static_cast<size_t>(focus_)] : nullptr;
    switch (key) {
        case VK_ESCAPE: Close(); break;
        case VK_TAB: MoveFocus(shift ? -1 : 1); break;
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN: {
            const int dir = (key == VK_LEFT || key == VK_UP) ? -1 : 1;
            if (!keyboardMode_) { SetFocus(focus_ < 0 ? 0 : focus_, true); break; }
            if (c && (c->kind == Kind::Segment || c->kind == Kind::Slider)) {
                ArrowInGroup((c->kind == Kind::Slider && (key == VK_UP || key == VK_DOWN)) ? -dir : dir);
            } else if (c && (c->kind == Kind::Tile || c->kind == Kind::AddTile)) {
                // Grid navigation: left/right by one, up/down by a row.
                const int delta = (key == VK_LEFT || key == VK_RIGHT) ? dir : dir * 3;
                const int target = focus_ + delta;
                if (target >= 0 && target < static_cast<int>(controls_.size()) &&
                    controls_[static_cast<size_t>(target)].group == kGroupTiles) {
                    SetFocus(target, true);
                }
            } else {
                MoveFocus(dir);
            }
            break;
        }
        case VK_HOME:
        case VK_END:
            if (c && c->kind == Kind::Slider) SetSpeedFromUia(key == VK_HOME ? 0.25 : 2.0);
            if (c && c->kind == Kind::Segment) {
                // Jump to the first / last segment of the group.
                const int base = c->group == kGroupFps ? kIdFps0 : kIdScale0;
                const int target = base + (key == VK_HOME ? 0 : 2);
                for (size_t n = 0; n < controls_.size(); ++n) {
                    if (controls_[n].id == target) { SetFocus(static_cast<int>(n), true); ActivateControl(static_cast<int>(n)); }
                }
            }
            break;
        case VK_RETURN:
        case VK_SPACE:
            if (!keyboardMode_) { SetFocus(focus_ < 0 ? 0 : focus_, true); break; }
            if (focus_ >= 0) ActivateControl(focus_);
            break;
        default: break;
    }
}

void Flyout::SetSliderFromX(float x) {
    for (const Control& c : controls_) {
        if (c.kind != Kind::Slider) continue;
        const float x0 = c.x + 10.0f, x1 = c.x + c.w - 10.0f;
        float t = (x - x0) / (x1 - x0);
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        SetSpeedFromUia(0.25 + std::round(t * 7.0f) * 0.25);
    }
}

void Flyout::SetSpeedFromUia(double v) {
    v = std::round(v * 4.0) / 4.0;
    if (v < 0.25) v = 0.25;
    if (v > 2.0) v = 2.0;
    if (std::fabs(v - model_.speed) < 1e-6) return;
    const double old = model_.speed;
    model_.speed = v;
    delegate_->SetSpeed(v);
    FlyoutUiaRaiseValue(uiaOwner_, kIdSpeed, old, v);
    Invalidate();
}

void Flyout::ActivateControl(int index) {
    if (index < 0 || index >= static_cast<int>(controls_.size())) return;
    const Control c = controls_[static_cast<size_t>(index)];
    RECT sr = ControlScreenRect(c);
    POINT below{sr.left, sr.bottom};
    switch (c.kind) {
        case Kind::PauseButton:
            delegate_->TogglePause();
            Refresh();
            break;
        case Kind::Link: RunModal(&Flyout::DoLibrary, below); break;
        case Kind::Tile:
            delegate_->SelectRecent(c.value);
            model_ = delegate_->GetFlyoutModel();
            FlyoutUiaRaiseSelected(uiaOwner_, c.id);
            Invalidate();
            break;
        case Kind::AddTile: RunModal(&Flyout::DoAdd, below); break;
        case Kind::Segment:
            if (c.group == kGroupFps) delegate_->SetFps(c.value);
            else delegate_->SetRenderScale(c.value);
            model_ = delegate_->GetFlyoutModel();
            StartSegmentAnim(c.group == kGroupFps ? 0 : 1);
            FlyoutUiaRaiseSelected(uiaOwner_, c.id);
            Invalidate();
            break;
        case Kind::Switch: {
            const bool on = !IsToggledOn(c);
            if (c.value == 0) delegate_->SetPauseOnBattery(on);
            else if (c.value == 1) delegate_->SetPauseForFullscreen(on);
            else delegate_->SetAutostart(on);
            knobFrom_[c.value] = knob_[c.value];
            knobStart_[c.value] = Now();
            model_ = delegate_->GetFlyoutModel();
            FlyoutUiaRaiseToggle(uiaOwner_, c.id, IsToggledOn(c));
            StartAnimationTimer();
            Invalidate();
            break;
        }
        case Kind::IconButton:
            if (c.id == kIdSettings) RunModal(&Flyout::DoSettings, below);
            else delegate_->ExitApp();
            break;
        default: break;
    }
}

void Flyout::RunModal(void (Flyout::*fn)(POINT), POINT pt) {
    // Menus and file dialogs take focus; that must not close the flyout.
    modal_ = true;
    pressed_ = -1;
    (this->*fn)(pt);
    modal_ = false;
    if (wnd_) {
        SetForegroundWindow(wnd_);
        Refresh();
    }
}

void Flyout::DoLibrary(POINT pt) { delegate_->ShowLibraryMenu(wnd_, pt); }
void Flyout::DoSettings(POINT pt) { delegate_->ShowSettingsMenu(wnd_, pt); }
void Flyout::DoAdd(POINT) { delegate_->AddWallpaper(wnd_); }

void Flyout::RaiseValueChanged(const Control&) {}

// =============================================================================
// Window procedure
// =============================================================================

LRESULT CALLBACK Flyout::WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        reinterpret_cast<Flyout*>(cs->lpCreateParams)->wnd_ = wnd;
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(wnd, GWLP_USERDATA, 0);
        return DefWindowProcW(wnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<Flyout*>(GetWindowLongPtrW(wnd, GWLP_USERDATA));
    return self && self->wnd_ ? self->Handle(msg, wp, lp) : DefWindowProcW(wnd, msg, wp, lp);
}

LRESULT Flyout::Handle(UINT msg, WPARAM wp, LPARAM lp) {
    const float toDip = 96.0f / static_cast<float>(dpi_);
    auto mx = [&] { return static_cast<float>(static_cast<short>(LOWORD(lp))) * toDip; };
    auto my = [&] { return static_cast<float>(static_cast<short>(HIWORD(lp))) * toDip; };
    switch (msg) {
        case WM_NCCALCSIZE:
            if (wp) return 0;   // no non-client area: the whole window is client
            break;
        case WM_NCHITTEST:
            return HTCLIENT;    // no resizing via the (invisible) thick frame
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(wnd_, &ps);
            Paint();
            EndPaint(wnd_, &ps);
            return 0;
        }
        case WM_SIZE:
            if (rt_) {
                const UINT32 w = LOWORD(lp), h = HIWORD(lp);
                if (FAILED(rt_->Resize(D2D1::SizeU(w, h)))) SafeRelease(rt_);
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && !modal_ && !keepOpenOnFocusLoss_ && anim_ != Anim::Closing) {
                closedAt_ = Now();
                Close();
            }
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_ACTIVATE;
        case WM_MOUSEMOVE: {
            if (!trackingMouse_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd_, 0};
                trackingMouse_ = TrackMouseEvent(&tme) != FALSE;
            }
            if (draggingSlider_) { SetSliderFromX(mx()); return 0; }
            const int h = HitTest(mx(), my());
            if (h != hover_) { hover_ = h; Invalidate(); }
            return 0;
        }
        case WM_MOUSELEAVE:
            trackingMouse_ = false;
            if (hover_ != -1) { hover_ = -1; Invalidate(); }
            return 0;
        case WM_LBUTTONDOWN: {
            const int h = HitTest(mx(), my());
            keyboardMode_ = false;
            pressed_ = h;
            if (h >= 0) {
                SetCapture(wnd_);
                focus_ = h;
                if (controls_[static_cast<size_t>(h)].kind == Kind::Slider) {
                    draggingSlider_ = true;
                    SetSliderFromX(mx());
                }
            }
            Invalidate();
            return 0;
        }
        case WM_LBUTTONUP: {
            const int h = HitTest(mx(), my());
            const int was = pressed_;
            const bool slider = draggingSlider_;
            draggingSlider_ = false;
            pressed_ = -1;
            if (GetCapture() == wnd_) ReleaseCapture();
            Invalidate();
            if (!slider && was >= 0 && was == h) ActivateControl(h);
            return 0;
        }
        case WM_CAPTURECHANGED:
            draggingSlider_ = false;
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            HandleKey(wp);
            return 0;
        case WM_TIMER:
            if (wp == kTimerAnim) Tick();
            else if (wp == kTimerStats) { stats_ = delegate_->GetFlyoutStats(); Invalidate(); }
            return 0;
        case WM_APP_FINISHCLOSE:
            FinishClose();
            return 0;
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            // Accent colour changed: follow it live.
            LoadTheme();
            Invalidate();
            return 0;
        case WM_APP_LOADTHUMBS:
            LoadThumbnails();
            return 0;
        case WM_APP_UIA_ACTIVATE:
            // UI Automation Invoke/Toggle/Select: run outside the UIA call.
            for (size_t i = 0; i < controls_.size(); ++i) {
                if (controls_[i].id == static_cast<int>(wp)) ActivateControl(static_cast<int>(i));
            }
            return 0;
        case WM_SETTINGCHANGE:
            if (wp == SPI_SETCLIENTAREAANIMATION) animate_ = AnimationsEnabled();
            if (lp && wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) {
                LoadTheme();
                ApplyWindowFrame();
                Invalidate();
            }
            return 0;
        case WM_GETOBJECT:
            return FlyoutUiaGetObject(this, wnd_, wp, lp, &uiaRoot_, &uiaOwner_);
        case WM_DESTROY: {
            KillTimer(wnd_, kTimerAnim);
            KillTimer(wnd_, kTimerStats);
            timerRunning_ = false;
            FlyoutUiaShutdown(wnd_, &uiaRoot_, &uiaOwner_);
            ReleaseDeviceResources();
            anim_ = Anim::None;
            wnd_ = nullptr;
            delegate_->OnFlyoutClosed();
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(wnd_, msg, wp, lp);
}

// Exposed for flyout_uia.cpp.
void FlyoutPostActivate(HWND wnd, int controlId) {
    PostMessageW(wnd, WM_APP_UIA_ACTIVATE, static_cast<WPARAM>(controlId), 0);
}

}  // namespace mesa
