// Mesa - lightweight animated wallpaper for Windows 10/11.
//
// Command line (all optional):
//   --window            render into a normal window instead of the desktop (debug)
//   --builtin N         use built-in shader N
//   --shader <file>     use an HLSL (.hlsl) or Shadertoy-style GLSL (.glsl) file
//   --video <file>      play a video file
//   --fps N             override the FPS cap
//   --exit-after S      quit after S seconds (for testing / measurements)
//   --report <file>     write run statistics (CPU, memory, frames) on exit
//   --flyout-test       open the tray flyout at 5 s and close it at 11 s; with
//                       --report, adds the flyout's latency, CPU and memory
//   --selftest <dir> [--video <file>]  headless render test, writes BMPs + report
//   --watchdog PID      internal: helper that restores the wallpaper if PID dies
#include "app.h"
#include "desktop.h"
#include "migration.h"
#include "selftest.h"

#include <shellapi.h>
#include <cwchar>

namespace {

constexpr wchar_t kMutexName[] = L"Local\\MesaWallpaper_SingleInstance";

std::wstring CleanExitEventName(DWORD pid) {
    return L"Local\\MesaWallpaper_CleanExit." + std::to_wstring(pid);
}

// Watchdog mode: wait (0% CPU) for the main process to end. If it ended
// without signalling a clean exit (crash, killed from Task Manager), restore
// the static wallpaper so the desktop doesn't stay black or frozen.
int RunWatchdog(DWORD pid) {
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!proc) return 1;
    HANDLE clean = CreateEventW(nullptr, TRUE, FALSE, CleanExitEventName(pid).c_str());
    HANDLE handles[2] = {proc, clean};
    DWORD r = WaitForMultipleObjects(clean ? 2 : 1, handles, FALSE, INFINITE);
    if (r == WAIT_OBJECT_0 && (!clean || WaitForSingleObject(clean, 0) != WAIT_OBJECT_0)) {
        Sleep(300);   // let the system finish tearing down the dead windows
        mesa::RestoreOriginalWallpaper();
    }
    if (clean) CloseHandle(clean);
    CloseHandle(proc);
    return 0;
}

HANDLE StartWatchdog() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"";
    cmd += exe;
    cmd += L"\" --watchdog " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS*) {
    // Best effort; the watchdog covers cases where this can't run.
    mesa::RestoreOriginalWallpaper();
    return EXCEPTION_CONTINUE_SEARCH;
}

void EnableEfficiencyMode() {
    // EcoQoS (Windows 11): lets the scheduler run us on efficiency cores at
    // low clocks. Harmless no-op on older systems. Defined locally because
    // older SDK/MinGW headers may lack these declarations.
    struct PowerThrottlingState { ULONG Version, ControlMask, StateMask; };
    PowerThrottlingState s{1 /*CURRENT_VERSION*/, 0x1 /*EXECUTION_SPEED*/, 0x1};
    using SetProcInfoFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    auto fn = reinterpret_cast<SetProcInfoFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
    if (fn) fn(GetCurrentProcess(), 4 /*ProcessPowerThrottling*/, &s, sizeof(s));
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    mesa::Options opt;
    std::wstring selftestDir;
    for (int i = 1; argv && i < argc; ++i) {
        const wchar_t* a = argv[i];
        const bool hasNext = i + 1 < argc;
        if (!wcscmp(a, L"--watchdog") && hasNext) {
            DWORD pid = static_cast<DWORD>(_wtoi(argv[i + 1]));
            LocalFree(argv);
            return RunWatchdog(pid);
        } else if (!wcscmp(a, L"--window")) {
            opt.windowed = true;
        } else if (!wcscmp(a, L"--builtin") && hasNext) {
            opt.builtinOverride = _wtoi(argv[++i]);
        } else if (!wcscmp(a, L"--shader") && hasNext) {
            opt.shaderOverride = argv[++i];
        } else if (!wcscmp(a, L"--video") && hasNext) {
            opt.videoOverride = argv[++i];
        } else if (!wcscmp(a, L"--fps") && hasNext) {
            opt.fpsOverride = _wtoi(argv[++i]);
        } else if (!wcscmp(a, L"--exit-after") && hasNext) {
            opt.exitAfterSeconds = _wtof(argv[++i]);
        } else if (!wcscmp(a, L"--swap") && hasNext) {
            ++i;
            opt.swapOverride = !wcscmp(argv[i], L"flip") ? 1 : (!wcscmp(argv[i], L"bitblt") ? 2 : 0);
        } else if (!wcscmp(a, L"--no-layered")) {
            opt.noLayered = true;
        } else if (!wcscmp(a, L"--flyout-test")) {
            opt.flyoutTest = true;
        } else if (!wcscmp(a, L"--report") && hasNext) {
            opt.reportPath = argv[++i];
        } else if (!wcscmp(a, L"--selftest") && hasNext) {
            selftestDir = argv[++i];
        }
    }
    if (argv) LocalFree(argv);

    if (!selftestDir.empty()) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        int rc = mesa::RunSelfTest(selftestDir, opt.videoOverride);
        if (SUCCEEDED(hr)) CoUninitialize();
        return rc;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS && !opt.windowed) {
        if (mutex) CloseHandle(mutex);
        return 0;   // already running
    }

    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SetUnhandledExceptionFilter(CrashFilter);

    // TEMPORARY (remove in a later version): carry settings and autostart
    // over from the app's previous name. Must run before Settings::Load.
    mesa::MigrateFromOldName();

    mesa::Settings s;
    s.Load();
    if (s.ecoQos) EnableEfficiencyMode();
    HANDLE clean = nullptr, watchdog = nullptr;
    if (!opt.windowed && s.watchdog) {
        clean = CreateEventW(nullptr, TRUE, FALSE, CleanExitEventName(GetCurrentProcessId()).c_str());
        watchdog = StartWatchdog();
    }

    mesa::App app;
    int rc = app.Run(inst, opt);

    if (clean) { SetEvent(clean); CloseHandle(clean); }
    if (watchdog) CloseHandle(watchdog);
    if (SUCCEEDED(com)) CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return rc;
}
