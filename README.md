# Mesa

[![build](https://github.com/anshulsamudayanan/mesa/actions/workflows/build.yml/badge.svg)](https://github.com/anshulsamudayanan/mesa/actions/workflows/build.yml)

A tiny animated desktop wallpaper for **Windows 10 and 11**, written in native
C++ with Win32 and Direct3D 11. It plays **shader wallpapers** (HLSL, plus
Shadertoy-style GLSL) and **looping videos** (MP4/WebM, hardware decoded)
behind your desktop icons. It is designed above all to use as little CPU, GPU
and memory as possible.

- One ~350 KB `Mesa.exe`: no installer, no runtime, no DLLs to ship.
- Lives in the system tray, with no main window. Click the icon for a small
  control panel (flyout).
- **Pauses itself completely** (0 % GPU, ~0 % CPU) when you can't see the
  wallpaper: a fullscreen game or app, a maximized window (checked per
  monitor), a locked screen, the display turned off, sleep, or, optionally,
  running on battery.
- Multi-monitor and per-monitor DPI aware.
- Restores your normal static wallpaper on exit, crash, or kill.

## Download

Grab `Mesa.exe` from the [Releases](https://github.com/anshulsamudayanan/mesa/releases)
page. Every push also produces a build artifact on the
[Actions](https://github.com/anshulsamudayanan/mesa/actions/workflows/build.yml) tab.

Put the exe anywhere and run it. A tray icon appears and the wallpaper starts.
Left-click the icon to open the control panel; right-click it for *Open* / *Exit*. Windows SmartScreen may warn about an
unsigned download; choose *More info → Run anyway*.

**Upgrading from LiteWall** (the app's previous name): just run `Mesa.exe`.
On first start it moves your settings from the old folder to `%APPDATA%\Mesa`
and carries over *Start with Windows*. Exit the old app first, then delete
`LiteWall.exe`. See [CHANGELOG.md](CHANGELOG.md).

To uninstall, untick *Start with Windows*, exit from the tray icon, delete the
exe, and optionally delete `%APPDATA%\Mesa`.

## Tray flyout

Left-click the tray icon to open the flyout (click it again, press Esc, or click
elsewhere to close it). Right-click the icon for a minimal *Open* / *Exit* menu.
Every change takes effect on the running wallpaper immediately and is saved.

| Part | What it does |
|---|---|
| Header | Current wallpaper and whether it is running; the round button pauses / resumes |
| Wallpapers | Your 5 most recently used wallpapers with live thumbnails (shaders render one frame; videos grab one frame, cached in `%APPDATA%\Mesa\thumbs`). Click to apply. **+** opens a file picker for a video or shader. **Library** lists the built-in shaders and *Open video / shader file...* |
| Frame rate | 15 / 30 / 60 FPS cap (24 FPS is in the Settings menu) |
| Render scale | 50 / 75 / 100 % of the monitor resolution (DWM upscales for free) |
| Speed | 0.25x to 2.00x animation and playback speed |
| Pause on battery | Stop animating when unplugged |
| Pause for fullscreen apps | Pause for fullscreen games/videos and for maximized windows (per monitor) |
| Start with Windows | Adds/removes `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\Mesa` |
| Footer | Live frame rate, CPU and memory (Task Manager's *Memory* column), updated each second while open. Gear: video scaling, 24 FPS, edit the settings file, open the settings folder. Power: exit and restore your static wallpaper |

The flyout follows the system light/dark setting and the Windows accent colour,
uses the Windows 11 acrylic backdrop (solid panel on Windows 10), and is fully
keyboard accessible (Tab / Shift+Tab, arrows in the segmented controls and the
wallpaper grid, Enter / Space) and exposed to Narrator through UI Automation.
It exists only while open: its window, Direct2D/DirectWrite objects and
thumbnails are freed on close.

Measured in CI (`--flyout-test`, Windows Server 2025, no GPU): first frame
52-73 ms after the click; Task Manager memory (private working set) 3.1 MB
before opening, 7.8 MB while open, 1.5 MB after closing; process CPU unchanged
while open (the CPU figure there is WARP rendering the wallpaper in software,
so it says nothing about a real GPU).

Hover the icon to see the current wallpaper and whether it is running or why it
is paused.

## Settings file

`%APPDATA%\Mesa\settings.ini`. Everything in the flyout is saved here, plus a
few extra knobs you can edit by hand (exit Mesa first):

```ini
[Mesa]
source=builtin            ; builtin | shader | video
builtin=0                 ; index of the built-in shader
path=                     ; shader or video file
fps=30
paused=0
pause_on_battery=0
pause_on_maximized=1
pause_on_fullscreen=1
render_scale_percent=100  ; 25..100: render shaders at lower resolution, DWM upscales for free
release_after_seconds=30  ; free GPU/decoder memory after being paused this long
video_fit=cover           ; cover | contain | stretch
eco_qos=1                 ; Windows 11 efficiency mode for the process
watchdog=1                ; helper process restores the wallpaper if Mesa is killed
speed_percent=100         ; 25..200 in steps of 25
recent0=builtin:0         ; recent0..recent4: the flyout's wallpaper grid (builtin:N, shader:PATH, video:PATH)
```

`render_scale_percent=50` is a great setting for soft shaders on a 4K
laptop. It cuts GPU work by 75 % and looks nearly identical.

## Build

Requirements: CMake ≥ 3.16 and either **Visual Studio 2019/2022** (MSVC) or
**MinGW-w64**. No other dependencies: Direct3D 11, DXGI and Media Foundation
are part of Windows.

### MSVC (Developer Command Prompt or any shell with CMake)

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
```

Output: `build\Release\Mesa.exe` (static CRT, so no VC++ redistributable is needed).

### MinGW-w64 on Windows (MSYS2 `mingw64` shell)

```bash
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### Cross-compile from Linux

```bash
sudo apt install g++-mingw-w64-x86-64-posix cmake
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Warnings are errors by default (`/W4 /WX`, or `-Wall -Wextra -Wpedantic
-Wshadow -Wconversion -Werror`). Pass `-DMESA_WARNINGS_AS_ERRORS=OFF` to relax that.

### Command-line options (for testing)

| Option | Meaning |
|---|---|
| `--window` | Render into a normal window instead of the desktop (debugging) |
| `--builtin N` / `--shader FILE` / `--video FILE` | Override the wallpaper for this run |
| `--fps N` | Override the FPS cap |
| `--exit-after S` | Quit after S seconds |
| `--report FILE` | On exit, write stats: attach mode, frames, CPU time, memory |
| `--flyout-test` | Open the flyout at 5 s and close it at 11 s; with `--report`, adds open latency and CPU/memory before, during and after |
| `--selftest DIR [--video FILE]` | Headless test: render every built-in shader (and optionally a video) offscreen to BMPs plus a pass/fail report |

### Releases

Pushing a tag like `v1.0.0` makes GitHub Actions build with MSVC, run the
tests, and publish a GitHub Release with `Mesa.exe` attached:

```bash
git tag v1.0.0
git push origin v1.0.0
```

## How it works

**Behind the icons.** Mesa sends the undocumented message `0x052C` to the
`Progman` window. That makes Explorer create a `WorkerW` window between the
icons and the wallpaper. There are two shell layouts:

- *Classic (Windows 10, Windows 11 before 24H2):* the icons
  (`SHELLDLL_DefView`) live in a top-level `WorkerW`, followed by a second
  `WorkerW` that paints the wallpaper. Mesa's windows become children of
  that second `WorkerW`.
- *Windows 11 24H2 and later:* the icons stay inside `Progman`, and the new
  `WorkerW` is also a child of `Progman`. DWM only composites children of
  `Progman` that are **layered**. So Mesa creates `WS_EX_LAYERED` (alpha
  255) children of `Progman`, z-orders them directly under `SHELLDLL_DefView`
  and above the system `WorkerW`. They present with flip-model DXGI swap
  chains: CI on the 24H2 shell showed that bit-blt presents into these windows
  are never composited, while flip-model presents are.

The layout is detected from the actual window tree, not the Windows version
number. When Explorer restarts (`TaskbarCreated`), Mesa re-attaches.

**Rendering.** There is one D3D11 device and one window plus swap chain per
monitor (physical pixels, per-monitor-v2 DPI aware). Each frame is a single
full-screen triangle with no vertex buffer. Frames are paced by a
high-resolution waitable timer, and the main loop sleeps in
`MsgWaitForMultipleObjectsEx`, so there is no busy waiting. `Present(0, 0)`
never blocks on vsync, and the frame latency is 1.

**Video.** A Media Foundation source reader is bound to the same D3D11 device
through a DXGI device manager, so decoding is hardware accelerated (DXVA) and
frames never leave the GPU. Each NV12 frame is copied into a texture and
converted to RGB in a pixel shader (BT.601/709, limited or full range). If
there is no hardware decoder, MF's software decoder with RGB32 output is used.
Audio is never decoded. At the end of the stream Mesa seeks to 0 and wraps
its clock, so the loop is seamless. The frame timer runs at
`min(FPS cap, video FPS)`, and ticks with no new frame skip drawing entirely.

**Pausing.** Nothing polls in a loop:
- WinEvent hooks track foreground changes, minimize/restore, move/size end,
  and cloak/uncloak (virtual desktops). The chatty location-change event is
  hooked *only for the foreground process*, so moving the mouse elsewhere
  doesn't wake Mesa. Events are debounced to one check per 200 ms.
- A monitor is paused when a visible, opaque, uncloaked window covers its work
  area (maximized) or the whole monitor (borderless fullscreen).
  `SHQueryUserNotificationState` catches exclusive-fullscreen games and
  presentation mode.
- WTS session notifications cover lock and disconnect.
  `RegisterPowerSettingNotification` covers display on/off/dimmed and AC/battery,
  and `WM_POWERBROADCAST` covers sleep.
- When fully paused, the frame timer isn't armed at all, so the thread just
  sleeps in the kernel.
- After `release_after_seconds`, Mesa frees the GPU device, swap chains
  and video decoder (and trims its working set) if the wallpaper isn't
  visible. It hides its windows so Explorer's static wallpaper shows through
  if you come back before it resumes. If the desktop is still visible
  (manual/battery pause), only the decoder is freed and the last frame stays
  on screen.

**Staying small.** `d3dcompiler_47.dll` (part of Windows) is only loaded to
compile a shader the first time; the bytecode is cached in
`%APPDATA%\Mesa\cache`, and the compiler is unloaded right away.
`mfplat`/`mfreadwrite` load only when a video is chosen, and `MFShutdown`
runs when it is closed. The process opts into EcoQoS on Windows 11, lowers its
GPU thread priority, and uses the segment heap.

**Restoring the wallpaper.** On exit, Mesa re-applies your current
wallpaper path with `SystemParametersInfo(SPI_SETDESKWALLPAPER)`, which makes
Explorer repaint and doesn't change your settings. An unhandled-exception
filter does the same on a crash. A tiny watchdog process (the same exe with
`--watchdog PID`) waits on the main process handle with zero CPU, and handles
the cases where Mesa is killed outright, e.g. *End task* in Task Manager.

## Adding your own shader

A wallpaper shader is one function:

```hlsl
// name: My Shader          <- optional; used as the menu label for built-ins
float4 mainImage(float2 fragCoord)   // pixel coordinates, origin bottom-left
{
    float2 uv = fragCoord / iResolution;
    float3 col = 0.5 + 0.5 * cos(iTime * 0.2 + uv.xyx * 3.0 + float3(0, 2, 4));
    return float4(col, 1.0);
}
```

These uniforms are provided:

| Name | Type | Meaning |
|---|---|---|
| `iTime` | `float` | Seconds of animation (stops while paused, so resuming is smooth) |
| `iTimeDelta` | `float` | Seconds since the previous frame |
| `iResolution` | `float2` | Render-target size in pixels (per monitor) |
| `iOffset` | `float2` | This monitor's top-left on the virtual desktop, for patterns that continue across monitors |
| `iFrame` | `float` | Frame counter |

**Use it without rebuilding:** save it as `something.hlsl` and choose
*Wallpaper → Open shader file...*. Edit it and use *Reload file*. Compile
errors are shown in a message box.

**Make it built-in:** put the file in `shaders/` and add its name to
`MESA_BUILTIN_SHADERS` in `CMakeLists.txt`. It is embedded into the exe
and appears in the menu under its `// name:` label.

**Shadertoy GLSL:** files ending in `.glsl` or `.frag` go through a small
compatibility layer. It maps `vec*`/`mat*`, `fract`, `mix`, `mod`,
`inversesqrt`, `iResolution` (as `vec3`) and `void mainImage(out vec4,
in vec2)`. It is best effort. Things that HLSL spells differently still need a
manual touch:
- single-value constructors such as `vec3(0.5)`: write `vec3(0.5, 0.5, 0.5)`,
  or rely on scalar promotion (`vec3 c = 0.5;`);
- `m * v` matrix products: use `mul(v, m)`;
- two-argument `atan(y, x)`: use `atan2`;
- textures and buffers: not supported.

**Keep it light.** The shader runs for every pixel of every monitor at your FPS
cap. Avoid big loops, prefer a few `sin`/`cos` over noise octaves, and test at
your native resolution. `render_scale_percent` is a safety valve.

## Measuring CPU, GPU and memory in Task Manager

1. Start Mesa and leave the desktop visible (minimize other windows),
   with a built-in shader at 30 FPS.
2. Open **Task Manager → Details**. Right-click a column header → *Select
   columns*, and enable **CPU**, **Memory (active private working set)**,
   **GPU** and **GPU engine**.
3. Find `Mesa.exe` (and the small second `Mesa.exe`, the watchdog,
   which should sit at 0 % and about 1 MB).
4. Watch for 30 seconds:
   - **CPU** should read `00`–`01` (Task Manager's CPU % is of *all* cores).
   - **Memory (private working set)** should be roughly 8–25 MB for shaders
     (it depends on the GPU driver), and more with a video playing.
   - **GPU** shows the share of the 3D engine. Expect low single digits for
     the built-in shaders on an integrated GPU at 1080p, 30 FPS.
5. Maximize a window over the desktop, lock the screen, or open a fullscreen
   game. CPU and GPU should drop to **0** within a fraction of a second.
   Memory drops after `release_after_seconds` (default 30 s), once the GPU
   resources are freed.

For exact numbers, run a timed measurement that writes a report:

```bat
Mesa.exe --exit-after 60 --report "%TEMP%\mesa-report.txt"
type "%TEMP%\mesa-report.txt"
```

The report contains `frames_presented`, `cpu_percent_total` (comparable with
Task Manager), `cpu_percent_of_one_core`, `private_mb` and
`peak_working_set_mb`. (Exit the tray instance first; only one instance runs at
a time.)

For per-frame GPU time, use **Windows Performance Recorder / GPUView**, or the
*GPU engine* graph in Task Manager's **Performance → GPU** tab.

## Project layout

```
src/        C++ sources (see CLAUDE.md for the architecture)
shaders/    built-in wallpaper shaders (embedded at build time)
assets/     icon (regenerate with tools/make_icon.py)
cmake/      shader embedding script, MinGW toolchain file
tests/      test media used by the CI self test
tools/      helper scripts
```

## License

MIT, see [LICENSE](LICENSE).
