# Mesa architecture

Mesa is a single native Win32 + Direct3D 11 executable. The working notes for
contributors (hard rules, source map, runtime flow, what has been verified on
which Windows layout) are in [`CLAUDE.md`](../CLAUDE.md); this page adds the
design of the tray flyout and the references it was built from.

## Tray flyout

The flyout is the app's only UI. It is entirely native: a Win32 popup window
drawn with Direct2D (`ID2D1HwndRenderTarget`) and DirectWrite. There is no web
code, WebView2 or UI framework in the app.

| Concern | How |
|---|---|
| Window | `WS_POPUP` tool window, created when opened and destroyed (with every D2D/DirectWrite object and thumbnail) when closed. `d2d1.dll`/`dwrite.dll` are loaded on first open. |
| Backdrop | Windows 11: `DWMWA_SYSTEMBACKDROP_TYPE = DWMSBT_TRANSIENTWINDOW` (acrylic), `DWMWCP_ROUND`, native shadow, panel tint `rgba(32,34,44,0.82)` drawn on top. Windows 10: solid `#20222C` with 12 px corners drawn by hand. |
| Layout | A flat list of controls in DIPs at 96 DPI (`Flyout::Layout`); the render target uses the monitor's DPI, so everything scales. The same list drives painting, hit-testing, keyboard focus and UI Automation. |
| Redraw | Only on input, while an animation runs (a 10 ms timer that exists only during the animation), and on the 1 s stats tick. |
| Animation | 150 ms fade + 8 px slide (open/close), 150 ms segmented-control pill slide, 120 ms switch knob. All skipped when Windows "Animation effects" is off (`SPI_GETCLIENTAREAANIMATION`, re-read on `WM_SETTINGCHANGE`). |
| Theme | Light/dark from `AppsUseLightTheme`, accent from `AccentPalette`, both followed live (`WM_SETTINGCHANGE "ImmersiveColorSet"`, `WM_DWMCOLORIZATIONCOLORCHANGED`). The accent is lightened until `#0B1020` text on it reaches 4.5:1. |
| Accessibility | `flyout_uia.cpp`: UI Automation fragment providers. Buttons (Invoke), switches (Toggle), segmented controls and the wallpaper grid (Selection + SelectionItem), speed slider (RangeValue). `UIAutomationCore.dll` loads only when a client such as Narrator asks. |
| Settings | Every control calls `FlyoutDelegate` (implemented by `App`), which applies the change to the running wallpaper and saves `settings.ini`. |

Measured cost (CI `--flyout-test`, Windows Server 2025, WARP, shader wallpaper
at 30 FPS; memory is Task Manager's "Memory" = private working set):

| | Idle (before opening) | Flyout open | After closing |
|---|---|---|---|
| Memory | 3.1 MB | 7.6 MB (+4.5 MB) | 1.4 MB |
| CPU, whole process | 15.1 % | 14.1 % | 13.0 % |

First frame 35 ms after the open request (21 ms with animations off). The CPU
column is dominated by WARP software-rendering the wallpaper; the flyout adds
nothing measurable. CI fails if the first frame takes 100 ms or more, or the
flyout costs 5 MB or more.

## Design references

The flyout's structure, spacing and interaction details were studied from the
21st.dev components below. They were used as reference only: nothing from them
is in the repository, and Mesa keeps its own colours, fonts and tokens. Code was
fetched only for the two marked "code studied"; the rest were studied from their
previews.

| Piece | Reference | What was taken |
|---|---|---|
| Flyout panel | [Popover with settings, halaska-studio](https://21st.dev/@halaska-studio/components/popover), [Floating Panel, klyv-ui](https://21st.dev/@klyv-ui/components/floating-panel) | Compact header, then rows of label + control; one soft shadow; generous inner padding. |
| Segmented control | [Segmented Control, ddoemonn](https://21st.dev/@ddoemonn/components/segmented-control) (code studied) | The selected pill slides between segments; selected text is drawn clipped to the pill so its colour flips exactly at the pill edge; hover only lifts unselected text; arrow keys and Home/End move the selection; the selected segment is the only tab stop; no animation under reduced motion. Also looked at [halaska-studio](https://21st.dev/@halaska-studio/components/segmented-control). |
| Switch with label and description | [Switch, coss](https://21st.dev/@coss.com/components/switch), [Switch with Label and Description, bundui](https://21st.dev/@bundui/components/switch10) | Label and muted description stacked on the left, switch on the right, the whole row is the target with a row-level hover. |
| Slider with value label | [Slider with labels, Origin UI](https://21st.dev/@originui/components/slider) (code studied), [Slider with label, coss](https://21st.dev/@coss.com/components/slider) | Label left / value right above the track; ring thumb (accent border, panel-coloured centre); accent range fill. Mesa adds a hover halo and a thicker ring while dragging. |
| Selectable image thumbnail grid | [UploadThing Image Grid, elements](https://21st.dev/@elements-/components/uploadthing-image-grid), [Interactive Image Selector, educalvolpz](https://21st.dev/@educalvolpz/components/interactive-image-selector) | Rounded tiles in a tight grid, a dashed "+" tile at the end, a clear selection ring. |
| Icon button | [Icon Button, amankaushik481](https://21st.dev/@amankaushik481/components/icon-button) | Ghost variant for the footer: no fill until hover, a slightly darker fill when pressed. |
| Metric / stats row | [Stats, Tailark](https://21st.dev/@meschacirung/components/stats) | A quiet row of metrics with light separators (Mesa uses `·` with tabular numbers so the values don't jitter each second). |
