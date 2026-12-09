// Mesa - tray flyout panel (Win32 + Direct2D/DirectWrite).
//
// Created only while open and destroyed on close, together with every
// Direct2D/DirectWrite object it owns. It draws only on interaction,
// animation frames, and the once-per-second stats update; there is no
// continuous render loop.
#pragma once

#include "common.h"

#include <shellapi.h>

#include <string>
#include <vector>

struct ID2D1Factory;
struct ID2D1HwndRenderTarget;
struct ID2D1SolidColorBrush;
struct ID2D1Bitmap;
struct ID2D1StrokeStyle;
struct ID2D1PathGeometry;
struct IDWriteFactory;
struct IDWriteTextFormat;
struct IDWriteTypography;

namespace mesa {

// What the flyout shows; produced by the App on demand.
struct FlyoutModel {
    struct Tile {
        std::wstring name;
        bool selected = false;
    };
    std::wstring wallpaperName;
    bool paused = false;          // user pause (Pause/Play button)
    bool autoPaused = false;      // paused for another reason (fullscreen app, battery, ...)
    std::vector<Tile> tiles;     // most recently used wallpapers (max 5)
    int fps = 30;
    int renderScalePercent = 100;
    double speed = 1.0;
    bool pauseOnBattery = false;
    bool pauseForFullscreen = true;
    bool autostart = false;
};

struct FlyoutStats {
    double fps = 0.0;
    double cpuPercent = 0.0;
    double memoryMB = 0.0;
};

// Implemented by App: every call applies immediately and saves settings.
class FlyoutDelegate {
public:
    virtual FlyoutModel GetFlyoutModel() = 0;
    virtual FlyoutStats GetFlyoutStats() = 0;
    virtual void TogglePause() = 0;
    virtual void SelectRecent(int index) = 0;
    virtual void AddWallpaper(HWND owner) = 0;                   // file picker
    virtual void ShowLibraryMenu(HWND owner, POINT screenPt) = 0;
    virtual void ShowSettingsMenu(HWND owner, POINT screenPt) = 0;
    virtual void SetFps(int fps) = 0;
    virtual void SetRenderScale(int percent) = 0;
    virtual void SetSpeed(double speed) = 0;
    virtual void SetPauseOnBattery(bool on) = 0;
    virtual void SetPauseForFullscreen(bool on) = 0;
    virtual void SetAutostart(bool on) = 0;
    virtual void ExitApp() = 0;
    // Thumbnail for recent tile `index`, w x h BGRA pixels (cached by the App).
    virtual bool GetThumbnail(int index, UINT w, UINT h, std::vector<uint8_t>& bgra) = 0;
    virtual void OnFlyoutClosed() = 0;

protected:
    ~FlyoutDelegate() = default;
};

class UiaElement;
struct UiaOwner;

class Flyout {
public:
    explicit Flyout(FlyoutDelegate* d) : delegate_(d) {}
    ~Flyout();

    bool IsOpen() const { return wnd_ != nullptr; }
    // anchor: the tray icon rectangle (screen pixels), used to find the monitor.
    bool Open(HINSTANCE inst, const RECT& anchor, bool keepOpenOnFocusLoss = false);
    void Close();              // animated
    void Refresh();            // model changed outside the flyout (e.g. via a menu)
    bool RecentlyClosed() const;   // closed by focus loss in the last few hundred ms
    HWND Window() const { return wnd_; }
    double OpenLatencyMs() const { return openLatencyMs_; }

    // ---- control model (shared with the UI Automation providers) ----
    enum class Kind { PauseButton, Link, Tile, AddTile, Segment, Slider, Switch, IconButton, Group };
    enum Group { kGroupNone = 0, kGroupTiles, kGroupFps, kGroupScale };
    struct Control {
        Kind kind;
        int id;                // stable identifier (UIA runtime id)
        float x, y, w, h;      // DIPs
        int group = kGroupNone;
        int value = 0;         // segment value / tile index / switch id
        bool focusable = true;
    };
    const std::vector<Control>& Controls() const { return controls_; }
    std::wstring AccessibleName(const Control& c) const;
    bool IsSelected(const Control& c) const;
    bool IsToggledOn(const Control& c) const;
    double SpeedValue() const { return model_.speed; }
    int FocusedIndex() const { return focus_; }
    void ActivateControl(int index);              // invoke / toggle / select
    void SetSpeedFromUia(double v);
    RECT ControlScreenRect(const Control& c) const;
    RECT WindowScreenRect() const;
    static const wchar_t* GroupName(int group);

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(UINT, WPARAM, LPARAM);

    bool CreateDeviceResources();
    void ReleaseDeviceResources();
    bool CreateTextFormats();
    void LoadTheme();
    void Layout();
    void Paint();
    void PaintThumbnails();
    void LoadThumbnails();
    void Invalidate();
    void StartAnimationTimer();
    void Tick();
    void FinishClose();
    void ApplyWindowFrame();
    void Position(float slideOffsetDip);

    int HitTest(float x, float y) const;
    void MoveFocus(int dir);
    void HandleKey(WPARAM key);
    void ArrowInGroup(int dir);
    void SetSliderFromX(float x);
    void SetFocus(int index, bool fromKeyboard);
    void RaiseFocusEvent();
    void RaiseValueChanged(const Control& c);
    void RunModal(void (Flyout::*fn)(POINT), POINT pt);
    void DoLibrary(POINT pt);
    void DoSettings(POINT pt);
    void DoAdd(POINT pt);

    FlyoutDelegate* delegate_;
    HWND wnd_ = nullptr;
    HINSTANCE inst_ = nullptr;
    UINT dpi_ = 96;
    RECT work_{};              // work area of the tray's monitor
    int taskbarEdge_ = ABE_BOTTOM;
    float heightDip_ = 600.0f;
    bool keepOpenOnFocusLoss_ = false;
    bool modal_ = false;       // a menu / file dialog is open: ignore focus loss

    FlyoutModel model_;
    FlyoutStats stats_;
    std::vector<Control> controls_;
    int hover_ = -1, pressed_ = -1, focus_ = -1;
    bool keyboardMode_ = false;
    bool draggingSlider_ = false;
    bool trackingMouse_ = false;

    // animation
    enum class Anim { None, Opening, Closing } anim_ = Anim::None;
    double animStart_ = 0.0;
    float openProgress_ = 0.0f;        // 0 hidden .. 1 fully shown
    // Segmented controls (0 = frame rate, 1 = render scale): the selected pill
    // slides between segments; position in segment units, -1 = none selected.
    float segPos_[2] = {0, 0};
    float segFrom_[2] = {0, 0};
    double segStart_[2] = {0, 0};
    bool animate_ = true;              // Windows "Animation effects" setting
    float SegmentGoal(int g) const;
    void StartSegmentAnim(int g);
    float knob_[3] = {0, 0, 0};        // switch knob positions 0..1
    double knobStart_[3] = {0, 0, 0};
    float knobFrom_[3] = {0, 0, 0};
    bool timerRunning_ = false;
    double closedAt_ = -1.0;
    double openRequested_ = 0.0;
    double openLatencyMs_ = -1.0;
    bool firstFrameDone_ = false;

    // theme
    bool dark_ = true;
    bool backdrop_ = false;            // Windows 11 acrylic active
    UINT32 accent_ = 0x7FB2FF;
    UINT32 accentHover_ = 0, accentPressed_ = 0;

    // Direct2D / DirectWrite (all released on close)
    ID2D1Factory* d2d_ = nullptr;
    IDWriteFactory* dwrite_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    ID2D1StrokeStyle* dashed_ = nullptr;
    IDWriteTextFormat* fmtTitle_ = nullptr;
    IDWriteTextFormat* fmtSub_ = nullptr;
    IDWriteTextFormat* fmtLabel_ = nullptr;
    IDWriteTextFormat* fmtLink_ = nullptr;
    IDWriteTextFormat* fmtTile_ = nullptr;
    IDWriteTextFormat* fmtSeg_ = nullptr;
    IDWriteTextFormat* fmtSegBold_ = nullptr;
    IDWriteTextFormat* fmtRow_ = nullptr;
    IDWriteTextFormat* fmtHint_ = nullptr;
    IDWriteTextFormat* fmtIcon_ = nullptr;
    IDWriteTextFormat* fmtIconSmall_ = nullptr;
    IDWriteTypography* tabular_ = nullptr;
    std::vector<ID2D1Bitmap*> thumbs_;
    std::vector<std::vector<uint8_t>> thumbPixels_;
    UINT thumbW_ = 0, thumbH_ = 0;
    bool thumbsLoaded_ = false;

    // UI Automation
    UiaOwner* uiaOwner_ = nullptr;
    UiaElement* uiaRoot_ = nullptr;
    friend class UiaElement;
};

}  // namespace mesa
