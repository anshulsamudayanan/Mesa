# CLAUDE.md: Mesa architecture and working notes

Mesa is a native Win32 + Direct3D 11 animated wallpaper for Windows 10/11.
**The overriding design goal is minimal CPU, GPU and RAM use.** Every change
should be judged against that goal. Targets: <1 % CPU and <40 MB RAM animating
a shader at 30 FPS; 0 % GPU and ~0 % CPU when paused.

## Hard rules

- C++17, Win32, D3D11, DXGI, Media Foundation only. No frameworks, no WRL/ATL
  (use `mesa::ComPtr` in `src/common.h`), no iostreams/regex, no exceptions/RTTI
  (MinGW builds use `-fno-exceptions -fno-rtti`; MSVC uses `/GR-`).
- One self-contained `.exe`. Only "core" system DLLs are statically imported.
  `d3dcompiler_47.dll`, `mfplat.dll` and `mfreadwrite.dll` are loaded with
  `LoadLibrary` on demand. Check with
  `x86_64-w64-mingw32-objdump -p build/Mesa.exe | grep "DLL Name"`.
- Never busy-wait or poll in a tight loop. The only wait is
  `MsgWaitForMultipleObjectsEx` in `App::Run`, and the frame timer is armed only
  while rendering.
- Zero warnings on both toolchains (`/W4 /WX`, or `-Wall -Wextra -Wpedantic
  -Wshadow -Wconversion -Werror`). CI enforces this.
- Code must build with both MSVC and MinGW-w64. Avoid compiler-specific APIs
  (e.g. use `_wfopen_s`, not `_wfopen`, since MSVC warns on the latter).

## Source map (`src/`)

| File | Responsibility |
|---|---|
| `main.cpp` | Entry point, command-line parsing, single-instance mutex, EcoQoS, crash filter, `--watchdog` helper process, `--selftest` dispatch |
| `app.h/.cpp` | `App`: hidden control window, main loop, frame pacing (high-res waitable timer), per-monitor render targets, pause state machine, long-pause resource release, tray command handling, `--report` writer |
| `desktop.h/.cpp` | `DesktopHost`: WorkerW/Progman attach (classic vs 24H2 layout), child window creation and z-order, monitor enumeration, wallpaper remember/restore, `DescribeTree()` diagnostics |
| `renderer.h/.cpp` | `Renderer`: one D3D11 device, swap chain per monitor (flip model, bit-blt fallback), full-screen-triangle draws for shaders and video, offscreen targets and readback for the selftest |
| `shaders.h/.cpp` | HLSL prelude and epilogue for wallpaper shaders, Shadertoy GLSL compatibility macros, internal VS and video PS, on-demand `D3DCompile` with an on-disk bytecode cache (`%APPDATA%\Mesa\cache`) |
| `video.h/.cpp` | `VideoSource`: MF source reader with a DXGI device manager (hardware decode), NV12/RGB32 output into an SRV texture, seamless loop, software fallback |
| `pause_monitor.h/.cpp` | `PauseMonitor`: WinEvent hooks (location changes scoped to the foreground process), debounced occlusion scan, WTS lock, display/AC power notifications, suspend, `SHQueryUserNotificationState` |
| `settings.h/.cpp` | `Settings` (INI in `%APPDATA%\Mesa\settings.ini`, written as UTF-16 so paths survive), HKCU Run autostart |
| `tray.h/.cpp` | Tray icon (`NOTIFYICON_VERSION_4`), Open/Exit menu, Library/Settings menus for the flyout, balloon errors, open-file dialogs |
| `flyout.h/.cpp` | `Flyout`: the tray panel. Win32 popup + Direct2D `HwndRenderTarget` + DirectWrite (both `LoadLibrary`'d on first open). DWM acrylic/rounded corners on Win11, hand-drawn solid panel on Win10. Created on open, destroyed (all resources) on close. Redraws only on input, animation (timer runs only while animating) and the 1 s stats tick. Talks to `App` through `FlyoutDelegate` |
| `flyout_uia.cpp` | UI Automation providers for the flyout (buttons/Invoke, switches/Toggle, segmented controls and wallpaper grid/Selection, speed/RangeValue). `UIAutomationCore.dll` is loaded only when a UIA client asks |
| `migration.h/.cpp` | **Temporary.** One-time move of `%APPDATA%\LiteWall` and the old Run value from the previous app name (see the file header for how to remove it). The only code that still mentions the old name |
| `selftest.h/.cpp` | Headless test: renders every built-in shader and the GLSL path offscreen, optionally decodes and loops a video, writes BMPs plus `selftest.txt` |
| `common.h/.cpp` | Windows header setup, `ComPtr`, `Log` (OutputDebugString, Debug builds only), paths, QPC clock |
| `resource.rc`, `mesa.manifest` | Icon, version info, manifest (PerMonitorV2 DPI, Win10 compat, segment heap) |

Built-in shaders live in `shaders/*.hlsl`. `cmake/EmbedShaders.cmake` turns
the list `MESA_BUILTIN_SHADERS` in `CMakeLists.txt` into
`build/generated/builtin_shaders.h` (raw string literals plus a name table
taken from `// name:` comments).

## Runtime flow

1. `wWinMain` parses args, takes the mutex, loads settings, enables EcoQoS,
   and starts the watchdog (`Mesa.exe --watchdog <pid>`). The watchdog
   waits on the process handle plus a "clean exit" event, and restores the
   wallpaper if the main process dies without signalling.
2. `App::Run` creates the control window and tray, then `CreateGpuResources()`:
   `DesktopHost::Attach`, one wallpaper window per monitor, the D3D device,
   swap chains, and `LoadSource()` (shader compile or video open).
3. `PauseMonitor::Start` registers hooks and notifications. Any relevant event
   leads to `App::EvaluatePause()` → `ComputeOcclusion` → `UpdateActiveState()`.
4. While rendering, each timer tick calls `RenderFrame()`: advance `animTime_`,
   draw each non-occluded target, `Present(0,0)`, then re-arm the timer.
   Paused means the timer is not in the wait set at all.
5. After `release_after_seconds` paused, `ReleaseForLongPause()` runs. If
   nothing is visible: free the device and swap chains and hide the windows
   (`gpuReleased_`). If the desktop is visible: close only the video decoder
   (`videoClosedForPause_`). `UpdateActiveState()` restores either case on
   resume.
6. On exit: report (optional), release, destroy windows,
   `RestoreOriginalWallpaper()` (re-applies the same wallpaper path so
   Explorer repaints), signal the clean-exit event.

## Desktop attach: what is verified

- `0x052C` is sent with `(0xD, 1)`. The legacy `(0, 0)` form is sent **only**
  if the first form created nothing, because Explorer reference-counts the
  request and a second call can destroy the new WorkerW.
- **24H2 layout** (icons' `SHELLDLL_DefView` is a child of `Progman`): the
  wallpaper windows are `WS_EX_LAYERED` (alpha 255) children of `Progman`,
  z-ordered right after DefView, with the system `WorkerW` kept at the bottom.
  CI runs on Windows Server 2025 (24H2 shell, no GPU/WARP), and the desktop
  test asserts that pixels behind the icons change. **Flip-model swap chains
  are required there; bit-blt presents are not composited** (verified in CI,
  so don't switch back).
- **Classic layout**: child of the WorkerW that follows the top-level window
  hosting DefView. This path has not been exercised in CI (the runner image
  only has the 24H2 shell); it follows the long-established technique.
- Explorer restarts are handled via the `TaskbarCreated` broadcast, which
  needs a top-level control window, not `HWND_MESSAGE`.

## Testing

- **Local (Linux container):** cross-compile with MinGW
  (`cmake -B build -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake`). Wine
  does not work in this container (wineserver crashes), so runtime testing
  happens in CI.
- **CI (`.github/workflows/build.yml`, windows-latest):** MSVC build with
  `/WX`, a MinGW cross build, `--selftest` (shaders, GLSL, video decode and
  loop with real `d3dcompiler_47` and MF), and desktop tests: visible behind
  the icons, maximized-window pause, video on the desktop, plus a bit-blt
  diagnostic. Screenshots and reports are uploaded as the `test-results`
  artifact. Fetch them with
  `gh api repos/<owner>/<repo>/actions/runs/<id>/artifacts` and then
  `.../artifacts/<id>/zip`.
- CPU numbers from CI come from WARP (software rasterization of every pixel),
  so they say nothing about real-GPU CPU use. Memory numbers are meaningful.
- Tags `v*` publish a GitHub Release with the MSVC exe.

## Flyout notes

- Layout constants are DIPs at 96 DPI; the render target is created with the
  monitor's DPI so D2D scales everything. Controls are a flat list (`Control`)
  used for painting, hit-testing, focus order and UIA alike.
- Text on the accent is `#0B1020`; the accent from the registry is lightened
  until it reaches 4.6:1 against that.
- DWM's `DWMWCP_ROUND` radius is fixed at 8 px on Windows 11, so the 12 px
  radius only exists in the Win10 hand-drawn fallback.
- The acrylic backdrop is not faded (a layered window would lose it); the
  content fades and slides over 150 ms.
- All animations (open/close, segmented pill slide, switch knob) are skipped
  when Windows "Animation effects" is off (`SPI_GETCLIENTAREAANIMATION`).
- Design references (21st.dev, reference only, never copied into the repo) and
  the flyout's architecture: `docs/architecture.md`.
- Thumbnails: `App::GetThumbnail` renders once (shader: `Renderer::RenderShaderToPixels`;
  video: a second `VideoSource`) and caches raw BGRA in `%APPDATA%\Mesa\thumbs`.
  They load after the open animation finishes.
- `--flyout-test` (CI) reports first-frame latency, CPU and private working
  set before/while open/after close.

## Ideas / known gaps

- Classic-layout attach and multi-monitor layouts are untested in CI (single
  monitor runner).
- Hardware video decode is untested in CI (no GPU); the software fallback is
  what CI exercises.
- Possible improvements: per-monitor wallpapers, a playlist/slideshow, shader
  hot-reload via `ReadDirectoryChangesW` (kept out so far to avoid a waiting
  thread), and a pause when Windows Energy Saver is on.
