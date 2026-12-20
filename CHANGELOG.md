# Changelog

All notable changes to Midori are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.3.3] - 2026-12-19

### Added

- Perspective Ruler (1-Point, 2-Point, 3-Point) & Ruler Enhancements
  - Added a pinned-string perspective ruler (`RulerKind::Perspective`) with an auto-follow cursor knot that pins at
    pen-down and snaps painting strokes along vanishing-point guide strings.
  - Added camera-parametrized creation and live editing controls (`Mode`, `FOV`, `Horizon` / `Pitch`, `Horizon tilt`,
    and `Grid rotation / Yaw`) that stay synchronized when vanishing points or guide legs are dragged on the canvas,
    plus a default `Perspective Ruler` tool in the ruler drawer.
  - Added color-coded vanishing point markers and axes defaulting to `X` (right, red), `Y` (up, green), and `Z`
    (forward, blue), editable two-line converging guide legs (draggable by both endpoints and edges) for tracing and
    off-canvas vanishing points, and Shift-drag orthogonal horizontal VP rotation along the horizon.
  - Added vanishing-point axis selection (`Auto`, `X`, `Y`, `Z`) with deadzone auto-detection in `Auto` mode and
    cycling via `Left`/`Right` arrow keys (plus bindable `ruler.axisPrevious` / `ruler.axisNext` actions).
  - Added perspective-plane selection transforms (`XY`, `XZ`, `YZ`): while transforming (`Ctrl+T`) with an active
    perspective rig, pressing `Left`/`Right` cycles the transform bounding box onto each perspective plane so moving,
    scaling, and rotating conform directly to the plane's vanishing points.
  - Required rulers and symmetry axes to be selected before dragging them on the canvas to prevent accidental nudges
    when tapping to select on a tablet, hid all rulers while drawing, capped ruler line opacity at 50%, and shortened
    perspective cursor guides into a compact crosshair.
  - Added per-ruler and per-axis custom color pickers across straight line, symmetry, and perspective rulers, and
    rendered axial and radial symmetry axes as dashed lines.
  - Added a dedicated per-canvas ruler undo/redo stack active whenever the Ruler tool is selected.
  - Built the evaluation and rendering pipeline on a curve-segment abstraction (`PerspectiveEvaluateCurve`) to support
    future curved perspective modes (5-point fisheye, 360° equirectangular) without changing stroke snapping or UI.
  - Added gradual fisheye curvature (`0%` rectilinear pinhole to `100%` full 5-point stereographic fisheye) to
    perspective rigs using generalized stereographic great-circle projection, with curved stroke/lasso snapping,
    curved edit-mode grids, and opposite VP display.
  - Added a configurable 3D axial preview grid (`Preview grid` density slider, `Off` to `4.0x`) for perspective rigs
    with per-segment foreshortening opacity fade so lines smoothly disappear as they bunch up toward the horizon or
    vanishing points, and fixed fisheye cursor crosshair sampling so X/Y/Z axes stay visible at all zoom levels.
  - Added ruler snapping to Select Lasso and perspective-plane (`2D` / `XY` / `XZ` / `YZ`) quadrilateral selection to
    Select Box (`StrokeQuadTo`, supporting `Shift` foreshortened perspective squares and boolean selection ops).
  - Added Hybrid Bezier Warp (`4×4` bicubic Bezier control-point mesh with coarse seed grid + Newton–Raphson inversion
    in the D3D12 transform compute shader) to selection transforms (`Ctrl+T`), toggled via the floating `Warp` pill or
    the `W` key, with coupled corner/tangent-handle editing (`Ctrl` for independent handles, `Alt` for axis lock), and
    integrated it directly into fisheye perspective-plane transforms (`XY`/`XZ`/`YZ`) so moving, scaling, and rotating
    bend pixels and the transform cage along the exact curved fisheye rails.
  - Added multi-layer selection transform (`Ctrl+T` / `Ctrl`-drag): selecting multiple paint layers or folders
    transforms, perspective-transforms, fisheye-warps, and Bezier-warps all selected paintable layers together in
    lockstep as a single undoable step.
  - Added a GPU Liquify tool (`ToolTarget::Liquify`, `liquify.cs.hlsl`) with Push, Bloat, Pinch, Twirl CW, and Twirl
    CCW modes, Size/Strength/Hardness controls, pen-pressure modulation, selection-mask clipping, zero-blur resampling
    from pre-stroke backups, and full multi-layer / folder support.
  - Added backward-compatible binary serialization for perspective rulers and custom ruler colors in canvas files,
    French/Japanese translations, and unit tests in `tests/test_ruler.cpp`.

## [0.3.2] - 2026-12-19

### Added

- Settings & Memory UI
  - Interactive LOD-style `MemoryTierBar` widget in Settings > Display for configuring the Tile Cache VRAM / Disk
    (QOI) budget with live per-tier usage bars.
  - Configurable `tileTransferSlots` setting (`16`–`256`, default `128`, restart required) in Settings > Display to
    tune concurrent GPU tile upload/download slots.
  - Clean Tracy memory plots (`Tile VRAM` and `Tile Disk (QOI)`) and `-ExePath` support in `scripts/run_perf.ps1`.
  - Timeout diagnostics in `debug.benchmark` logging upload slot states, atlas occupancy, and pending composite counts.

### Changed

- Tile Streaming & Action-First Architecture
  - Replaced visibility-first eviction with an Action-First tile architecture: active actions (strokes, selections,
    color adjustments, levels, layer composites/merges, history) take VRAM priority over passive visible tiles while
    protecting the active composite working set (`compositeActivePositions`) and building zoomed-out mips
    (`TileMipsSchedule`) before root mip-0 eviction.
  - Replaced full-atlas eviction scans with a rotating clock-hand cursor (`evictCursor`), bounded candidate sampling,
    and a 1-bit `TileFlags::MipsLoaded` flag (eliminating hash-map lookups during eviction).
  - Simplified tile caching to 2 tiers (`VRAM` ↔ `Disk (QOI)` via OS-page-cached `mmap` libmdbx with 16 KiB pages)
    and added a single-`memcpy` fast path in `TileDecode` for contiguous mip levels.
- D3D12 Async Copy Queue & Barrier Optimization
  - Moved full-slice tile uploads (`mip 0` color and selection tiles) onto a dedicated asynchronous D3D12 `COPY`
    queue with deferred residency (`TileFlags::Loaded` set on `copyFence` completion), allowing `GpuFrame` and UI
    rendering on `DIRECT` to overlap PCIe DMA uploads without stalling.
  - Added lazy tile-pool state tracking (`TilePoolsEnsureState`) to coalesce consecutive compute UAV passes with
    single global UAV barriers, limited busy-atlas barriers to mip 0, and relied on D3D12 implicit
    `COMMON → PIXEL_SHADER_RESOURCE → COMMON` promotion/decay to eliminate tile-pool barriers in `GraphicsRecord`.

### Fixed

- Fixed a circular VRAM deadlock in `CompositePrepare` where un-ready composite shells allocated and pinned atlas
  cells before their child sources finished streaming in.
- Fixed `kBenchEditPaste` in `debug.benchmark` leaving transform mode open and blocking subsequent stages.

## [0.3.1] - 2026-12-19

### Added

- Painting & Rulers
  - Straight line ruler tool with automatic cursor snapping (shown at 1 px when snapped, or all rulers shown while
    the ruler tool is active).
  - Axial and radial symmetry rulers (always visible in yellow at 1 px when active, with multi-select support and
    quick ruler/symmetry toggles when using paint, erase, select or transform tools).
  - Additional default brushes.
- Color Adjustments
  - Hue / Saturation / Lightness / Contrast window (`Ctrl+U`) and Bezier-curve Levels / Histogram window (`Ctrl+L`)
    with per-channel toggles (`R`, `G`, `B`, `A`), operating on the active selection with live GPU preview.
- Selection & Export
  - Export zones panel and interactive export zone framing.
  - Pixel size badge (`W × H px`) displayed below the active selection.
- Settings & Performance
  - Dedicated `R8_UNORM` selection tile pools (`SelectionAtlasState`) with a configurable "VRAM budget (MB)" slider in
    Settings > Display (`vramBudgetMb` in `preferences.json`) and Color/Selection pool switcher in the Tile Atlas
    debug window.
  - "Transparent window" option in Settings > Display (`transparentWindow`, off by default, restart required): defaults
    to an opaque HWND swapchain with `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` (when supported) and triple buffering for
    lower display latency, keeping DirectComposition transparency opt-in.
  - Clear Tile Pool and Clear Disk Cache buttons in the Tile Atlas debug window.
- Development
  - Expanded Tracy CPU/GPU profiling zones, tile/selection/stroke plots, split `Update`/`Render` frame marks, and a
    benchmark/Tracy capture script.
  - Added CLI benchmark flags (`--benchmark`, `--benchmark-exit`, `--benchmark-out`, `--benchmark-wait-tracy`) with
    optional JSON output alongside `benchmarks.csv`, and made `TRACY_ENABLE` a configurable CMake option.
  - Expanded `debug.benchmark` with **Selection** (rect, lasso, add, subtract, intersect, exclude, transform, color
    adjust, levels, delete, clear), **Layers** (new, folder, opacity sweep, blend, hide/show, lock/unlock, move,
    merge, delete), **History** (undo/redo), and **Edit** (copy, cut, paste) phases, with `benchmark.<action>` Tracy
    zones and start/end timeline messages.
  - Added a benchmark progress window (phase steps, progress bar, live timings, cancel button, and 30 s stall
    watchdog) and a completion modal dialog.
  - Added file logging to `log.txt` next to the executable alongside the MSVC debug sink.
  - Added local `scripts/run_perf.ps1` (captures timestamped
    `YYYY-MM-DD-HH-mm-ss-midori-v<version>-msvc-x64-<config>.tracy` traces via `tracy-capture`) and
    `scripts/compare_perf.py`.

### Changed

- Performance & Scheduling
  - Split `AppUpdate` and `AppRender`, paced `AppUpdate` to frame-ready boundaries, split Compute and Graphics command
    lists in `Submit()` so GPU stroke/composite work overlaps CPU UI layout, and deferred swapchain `ResizeBuffers`
    until `WM_EXITSIZEMOVE`.
  - Replaced atlas eviction map scans with sparse bitsets, moved stroke tile tracking to 8×8 Morton chunks, made
    `TilePoolCreate` non-blocking via background prefetch, added 8×8 chunk culling with a shared solid-selection tile,
    and moved transform tile updates to per-render.
  - Optimized `TilesMarkVisible`, `TileCompositesSchedule`, `TileDrawn` and `PageTableFill` to eliminate per-tile
    hash-map lookups and clean-tile composite sorting.
- Painting & UI
  - Default lasso fill and erase tools now use a flow of `1.0`, always show marching ants while drawing, and allow
    holding the eyedropper modifier on any layer paint tool.
  - Less invasive tab layout and refined tablet pen packet handling.
- Development
  - Standardized Windows builds on MSVC (`build/` output directory) and removed Clang build presets.

### Fixed

- Selection & Painting
  - Fixed self-overlapping lasso fill/erase paths and removed the gray artifact line between marching-ant dashes.
  - Fixed stale viewport / transform micro-desyncs during fast panning or large transforms, and fixed small rectangle
    selections spawning uninitialized tiles.
- History
  - Undoing back to the file's last saved state now clears the modified flag.
- Performance & Export
  - Fixed `GraphicsTileAtlasPending` and `GraphicsSelectionAtlasPending` staying `true` after a background prefetch
    completed without being consumed, which stalled `AppBusy` and `debug.benchmark`.
  - Fixed PNG export stalling on un-composited tiles by running `ExportUpdate` after `TilesMarkVisible` (which cleared
    `canvas.compositeWants`) in `AppRender`.
- Development & Profiling
  - Fixed Tracy `FrameMark` and `Update`/`Render` frame marks so default, `Update`, and `Render` frames are all
    recorded accurately instead of gating `FrameMark` on pending Win32 messages.
  - Fixed `debug.benchmark` skipping the selection phase (now creates the selection layer via `LayerSelectionTake`),
    colliding on a stale temp `.mori` file during save, computing zoom before `AppLayoutUpdate` on reopen, resetting
    the undo timer between steps, and clearing history on oversized selection edits.

## [0.3.0] - 2026-12-08

### Added

- Selection
  - Holding `Alt` while moving a selection transform locks translation to the view's horizontal or vertical axis
    (respecting view rotation).
  - Holding `Alt` while scaling a selection transform snaps scale to multiples of 50% (50%, 100%, 150%, 200%, ...)
    and powers of two below 50% (25%, 12.5%, ...). Pressing or releasing `Alt` or `Shift` mid-drag updates the move,
    scale or rotation immediately.

### Changed

- Selection
  - `Alt` now snaps transform rotation to 15° (replacing `Shift`), matching navigation and brush adjustment.
  - Distorting a transform handle (moving a corner or edge alone) moved from `Alt + drag` to `Ctrl + drag` in
    transform mode (leaving `Ctrl`-held quick-transform on scale).

## [0.2.11] - 2026-11-26

### Changed

- Selection
  - *Off-theme:* The selection outline's 8-pixel black-and-white dashes now march along the edge at one pixel every
    100 ms, waking the main loop only on each step while a selection outline is shown.

### Fixed

- Layers
  - Hiding a layer or folder with more than 64 visible tiles only hid the first 64 tiles (`kCompositesPerUpdate`),
    leaving the remaining tiles visible on screen because hidden layers still queued composite requests for positions
    whose root composite tile had already been deleted.

## [0.2.10] - 2026-11-25

### Added

- Development
  - NSIS Windows installer (`packages/installer.nsi`, built on demand with `--target midori_installer` into
    `build/<preset>/installer/midori-v<version>-setup.exe`): installs `midori.exe`, `lang/` and `brushes/round.mdsl`,
    with optional Start Menu and Desktop shortcuts, `.mori` file association and an uninstaller.

### Changed

- Development
  - Standardized the CMake project and app name (`PROJECT_NAME` / `MIDORI_NAME`) to lowercase `midori`.
  - Updated `README.md` with a concise overview of Midori's current features.

## [0.2.9] - 2026-11-24

### Added

- Canvas
  - *Off-theme:* "Default zoom" slider in Settings > Display (`zoomDefault` in `preferences.json`): sets the zoom a new
    or reset view takes (`view.reset` and the Reset button in the View panel).

## [0.2.8] - 2026-11-24

### Changed

- Development
  - Debug builds embed `data/win32/icon_d.ico` as the executable and window icon instead of `data/win32/icon.ico`.

## [0.2.7] - 2026-11-24

### Added

- Painting
  - *Off-theme:* "Smoothing" and "Stroke tail" sliders in the Tool panel for path brush tools (`smoothing` in 0.0..10.0
    and `smoothingTail` in 0.0..1.0 in `tools.json`): interpolates the stroke path with a Centripetal Catmull-Rom
    spline, filters out hand tremor above 1.0, and extrapolates the final spline segment on release up to the chosen
    tail length while interpolating pressure and tilt to the end.
  - Brush textures build a full mip chain on load and sample the mip level matching the stamp's diameter on the canvas,
    with an optional float LOD bias as a second argument in `mdsl` (`tex(uv, bias)`).

## [0.2.6] - 2026-11-24

### Added

- Canvas
  - *Off-theme:* "Tile LOD bias" slider in Settings > Display (`tileLodBias` in `preferences.json`, from -3.00 to
    +3.00): shifts the tile mip level chosen for a view's zoom. Negative values keep finer tiles when zoomed out;
    positive values pick coarser tiles sooner.

## [0.2.5] - 2026-11-16

### Fixed

- Input
  - Switching away from a window with Alt+Tab left Alt held in Midori, which kept the eyedropper active. Losing focus
    now clears held modifiers and other temporary input and UI state.

## [0.2.4] - 2026-11-11

### Fixed

- Development
  - The in-app benchmark painted nothing and never finished when the current tool used another brush than the built-in
    one: it waited for the built-in brush, which only compiles once a tool picks it. It now asks for it, times from its
    first stroke, and logs why it stops whenever it does.

## [0.2.3] - 2026-11-11

### Added

- Development
  - Tests: `midori_tests`, run by `ctest --preset <preset>`, a small runner of Midori's own with no dependency. They
    cover tile keys and their order, the atlas's Morton cells, curves, mdsl (the built-in brush, determinism, errors),
    key bindings and sequences, fuzzy search, viewport math and colour conversions.
  - CPU benchmark: `midori_bench`, the fastest and median time per call of mdsl translation and stamp(), QOI tile
    encoding and decoding, the F1 search, curve baking, key presses and OkLab conversions.
  - In-app benchmark (Debug > Benchmark, `debug.benchmark`): paints a generated 4-layer canvas, sweeps the view across
    it, saves, opens and exports it in a tab of its own, then shows the timings in the statistics window and appends
    them to `benchmarks.csv` beside `preferences.json`.

### Changed

- Development
  - The core builds as a static library, `midori_core`, which the app, the tests and the benchmark link.

## [0.2.2] - 2026-11-11

### Changed

- Portability
  - Canvas files and tile caches open through one helper: libmdbx's wide-path calls on Windows, which keep paths
    with accented characters working there, and its UTF-8 calls elsewhere. The core no longer calls Windows-only
    libmdbx functions, a first step toward the iPad port.

## [0.2.1] - 2026-11-11

### Added

- Files
  - *Off-theme:* "Include the background colour" check box under the file type when exporting, on by default and
    remembered until Midori closes. Checked, the image is drawn over the canvas's background colour as the view shows
    it, a selection's in its shape; unchecked, it keeps its transparency.

### Changed

- Files
  - The open and save dialogs use the system's modern file dialog (IFileDialog) instead of the older one.

## [0.2.0] - 2026-11-11

Groundwork. This first version carries one off-theme change, approved because the proof of concept could not get an
image out.

### Added

- Files
  - *Off-theme:* Export to PNG (File > Export..., Ctrl+Shift+E, `canvas.export`): what the canvas shows, without the
    background colour so transparency is kept. The selection exports its bounds through its coverage; without one,
    everything drawn, cropped to the visible pixels. Up to 16384 pixels a side.

## [0.1.0] - 2026-11-11

The proof of concept: an infinite, tiled raster canvas on Windows (Direct3D 12).

### Added

- Canvas
  - Infinite canvas made of 256x256 tiles, streamed in and out of a GPU tile atlas as the view moves.
  - Navigation: pan, zoom, rotate (snapping to 15°), and flip horizontally or vertically, held on Space.
  - Navigation with the mouse alone: right drag pans, the wheel zooms around the pointer, and the wheel during a right
    drag rotates around it, 15° a notch.
  - Zoom steps through texel-friendly levels (=, -, numpad + and -), and Ctrl+1 for the actual size.
  - Navigation history: Space+Z goes back to the previous view and Space+Shift+Z forward again. A quick run of wheel
    notches or zoom keys is one step.
  - Transforms snap to whole pixels, so an unrotated canvas stays sharp at whole zoom levels.
  - Coarser tile levels used when zoomed out, rebuilt after an edit.
  - Display filters: nearest, bilinear, bicubic, Mitchell, Lanczos-2 (default) and Lanczos-3.
  - Background colour in the View panel.
- Files
  - The `.mori` canvas file, stored with libmdbx, with tiles compressed as QOI.
  - New, Open, Save and Save As, asking before unsaved changes are lost.
  - Recent files, and a setting to reopen the files that were open at the last exit, each with its view (position,
    zoom, rotation and flips).
  - Files given on the command line each open in their own window.
  - Tiles not shown are moved to a temporary disk cache, so canvases can be larger than video memory.
  - Autosave: every 3 minutes of activity, unsaved canvases are written to a recovery folder, never over their files.
    After a crash, the next launch offers to recover them as unsaved canvases.
- Painting
  - Brush strokes with pen pressure and tilt through Wintab, falling back to the mouse.
  - Flow and opacity that behave like Photoshop's: a stroke never goes past its opacity, even over itself.
  - Blend modes: Normal, Multiply, Add, Screen, Normal (OkLab), Min, Max and Erase.
  - Erasing is a blend mode, so one brush paints and erases. Its colour sets how much of each channel is removed.
  - Box and lasso shapes filled with the brush.
  - Brush outline under the pointer.
  - Brush size, opacity and hardness changed by dragging (F, Shift+F, Ctrl+F).
  - Brush size in steps ([ and ]) and opacity by tenths from the number keys (1 to 9, 0 for full).
- Brushes
  - mdsl, Midori's brush language: a brush is a `.mdsl` file with a `stamp()` run on the CPU and a `paint()` run on
    the GPU, compiled when Midori runs and read again whenever the file changes.
  - Brush params with sliders, curves and textures declared in the brush file.
  - Each param can follow pressure, tilt, speed or randomness through a curve.
  - `round.mdsl`, the built-in round brush, which also documents the language.
- Tools
  - A tool library (`tools.json`) and a toolbar arranged from it (`workspace.json`). Each tool is a brush with a
    shape, a target (layer, selection or tags) and a blend mode or selection operation.
  - Toolbar slots holding several tools, cycled by pressing the slot's key again.
  - Duplicating, renaming and deleting tools.
  - Eyedropper tool (I): dragging over the canvas picks a colour into the current colour slot, either what the canvas
    shows (layers over the background) or the active layer's own colour. Any tool can become one by targeting the
    colour.
  - Holding Alt with a brush in paint mode picks colours like the eyedropper (`tool.eyedropper`).
- Colours
  - Colour panel with several colour slots (X and Shift+X cycle through them) and recently painted colours.
- Layers
  - Layers and folders, with opacity, blend mode, visibility and names.
  - New, delete, move, merge down and flatten a folder.
  - Selecting several layers at once.
  - Locking layers, from their lock box or `layer.toggleLocked`: a locked layer's pixels take no painting, erasing,
    cutting or transforming, and a locked folder locks everything inside it. Undoable.
- Selection
  - Rectangle and lasso selections, combining with the previous one by replace, add, subtract, intersect or exclude
    (Shift, Alt and Shift+Alt while dragging).
  - Strokes paint only inside the selection.
  - Selection outline drawn as dashes.
  - Delete clears the selected pixels; Ctrl+D selects nothing.
- Transform
  - Ctrl+T moves, scales and rotates the selected pixels. Alt drags a corner or an edge alone, for a perspective
    distortion. Enter applies the transform, Escape cancels it.
  - Holding Ctrl with any tool shows the selection's transform box, ready to drag.
- Clipboard
  - Copy, cut and paste images, shared with other applications as PNG and bitmap.
  - Pasting puts the image in a new layer, ready to transform. A Midori copy pastes back where it came from.
- Tags
  - Tags name areas of the canvas to organize it and find them again. The Tag tool adds or removes areas from the
    checked tags.
  - Tags panel to select, rename and colour tags, and jump between their areas (Left and Right).
  - Deleting a tag from a right click on it, or from the F1 search (`tag.delete`), after confirming.
- Windows, tabs and split views
  - Several canvases in one window as tabs, and one canvas shown again in another tab, pane or window from its own
    position. New and Open add a tab.
  - Split a pane right (Ctrl+K, Right) or down (Ctrl+K, Down), resize the split by dragging the handle between them,
    and focus a pane by clicking in it.
  - New window showing the current canvas (Ctrl+K, N), duplicate a tab (Ctrl+K, D), close a tab (Ctrl+W or middle
    click), and go through a pane's tabs (Ctrl+Tab and Ctrl+Shift+Tab).
  - A pane shows its tab strip once it holds two tabs.
  - Reopening the last files brings each window's files back as its tabs.
- Undo and redo
  - For strokes, transforms, selections and layer changes (Ctrl+Z, Ctrl+Shift+Z or Ctrl+Y).
- Interface
  - Panels for the view, tool, toolbar, tools, layers, tags, colours, settings and help.
  - Every command is an action. F1 searches them, and also layers, tools, tags, recent files and settings.
  - Key bindings can be changed in `keybinds.json`, including sequences of keys and keys that act while held.
  - A popup lists the keys that can follow a started key sequence.
  - English, French and Japanese, following the system language unless one is chosen in the settings.
  - Text drawn with the system's fonts through FreeType.
  - Fullscreen (F11) and hiding the interface (Tab).
  - Preferences kept between runs in `preferences.json`.
- Debugging
  - Tile atlas viewer, tile cell outlines on the canvas, statistics on memory, jobs, caches and queues, and Tracy
    profiling.

### Changed

- Brush params can follow several inputs at once (pressure, tilt X, tilt Y, speed and random), each through its own
  curve. The value painted is the param's value times every input's curve. Older `tools.json` files, with one input per
  param, still load.

### Fixed

- Painting and drawing far from the canvas origin no longer loses precision.
- No more seams between tiles while zooming.
- Tiles being edited now match the zoomed-out levels of the tiles around them.
- The scroll bar of the F1 search now scrolls.
