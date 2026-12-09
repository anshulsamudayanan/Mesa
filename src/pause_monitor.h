// Mesa - decides when rendering must pause, using system notifications
// (WinEvent hooks, WTS session changes, power settings) rather than polling.
#pragma once

#include "common.h"
#include "renderer.h"

#include <vector>

namespace mesa {

// Posted to the control window (debounced) when window layout may have changed.
constexpr UINT_PTR kTimerOcclusion = 10;

class PauseMonitor {
public:
    ~PauseMonitor() { Stop(); }

    bool Start(HWND control);
    void Stop();

    // Feed messages from the control window. Returns true if pause-relevant
    // state changed and the caller should re-evaluate.
    bool HandleMessage(UINT msg, WPARAM wp, LPARAM lp);

    bool SessionLocked() const { return locked_ || disconnected_; }
    bool DisplayOff() const { return displayOff_; }
    bool Suspended() const { return suspended_; }
    bool OnBattery() const { return onBattery_; }
    // Exclusive-fullscreen Direct3D app or presentation mode (any monitor).
    bool ExclusiveFullscreen() const;

    // Marks each target occluded if a maximized / fullscreen window covers it.
    void ComputeOcclusion(std::vector<RenderTarget>& targets, bool checkMaximized, bool checkFullscreen) const;

    // Called by the WinEvent callback.
    void OnWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);

private:
    void HookForegroundProcess(HWND fg);
    void ScheduleCheck();

    HWND control_ = nullptr;
    HWINEVENTHOOK globalHooks_[4] = {};
    HWINEVENTHOOK locationHook_ = nullptr;
    DWORD locationPid_ = 0;
    HPOWERNOTIFY displayNotify_ = nullptr;
    HPOWERNOTIFY powerSourceNotify_ = nullptr;
    bool wtsRegistered_ = false;
    bool checkPending_ = false;

    bool locked_ = false;
    bool disconnected_ = false;
    bool displayOff_ = false;
    bool suspended_ = false;
    bool onBattery_ = false;
};

}  // namespace mesa
