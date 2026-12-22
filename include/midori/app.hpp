#pragma once

#include "midori/action.hpp"
#include "midori/base.hpp"
#include "midori/canvas.hpp"
#include "midori/history.hpp"
#include "midori/input.hpp"
#include "midori/platform.hpp"
#include "midori/stroke.hpp"
#include "midori/tag.hpp"
#include "midori/text.hpp"
#include "midori/tile.hpp"
#include "midori/tool.hpp"
#include "midori/ui.hpp"
#include <array>
#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Midori {

struct AppInitInfo {
    std::span<const std::filesystem::path> files; // from the command line, each opened in its own window
    std::filesystem::path benchmarkOut;           // when non-empty, writes benchmark JSON/CSV here
    bool benchmark{};                             // start debug.benchmark automatically after init
    bool benchmarkExit{};                         // quit the app once the benchmark ends
};

enum struct NavigateMode : std::uint8_t {
    None,
    Pan,
    Zoom,
    Rotate,
};

// The one navigation drag in progress, on `view`. Every pointer move recomputes from the start.
struct NavigateState {
    Viewport viewportStart; // where the current mode started from
    Viewport gestureStart;  // where Space + drag started, whatever modes it went through: one history step
    float pointerStartX;    // client-area physical pixels
    float pointerStartY;
    CanvasView view{kCanvasViewInvalid};
    NavigateMode mode{}; // None while not navigating
    Button button{};     // Left: with view.navigate held, the modes from the modifiers; Right: a pan alone
};

// Pointer distance from the center, in DIPs, for an opacity or hardness of 1.
constexpr float kBrushAdjustRangeDips = 150.0f;

enum struct BrushAdjustMode : std::uint8_t {
    None,
    Radius,
    Opacity,
    Hardness,
    LayerOpacity, // of `layer`, not the brush
};

// Among `params`, or -1: what a brush adjust sets, the param named size for Radius, opacity for Opacity and hardness
// for Hardness.
inline int BrushAdjustParam(std::span<const MdslParam> params, BrushAdjustMode mode) noexcept {
    switch (mode) {
        case BrushAdjustMode::Radius:
            return BrushParamFind(params, "size");
        case BrushAdjustMode::Opacity:
            return BrushParamFind(params, "opacity");
        case BrushAdjustMode::Hardness:
            return BrushParamFind(params, "hardness");
        case BrushAdjustMode::LayerOpacity:
        case BrushAdjustMode::None:
            break;
    }
    return -1;
}

// The one brush value, or layer opacity, being set by the pointer's distance from a fixed center, on `view`. The brush
// or layer holds the value live; canceling puts `startValue` back, keeping a layer opacity records one undo step.
struct BrushAdjustState {
    float centerX;              // client-area physical pixels
    float centerY;
    float distance;             // from the center at the last pointer move
    float value;                // before clamping and snapping
    float startValue;
    Layer layer{kLayerInvalid}; // LayerOpacity: the canvas's active layer when it started
    CanvasView view{kCanvasViewInvalid};
    BrushAdjustMode mode{};     // None while not adjusting
};

enum struct TransformDrag : std::uint8_t {
    None,
    Move,    // inside the box
    Rotate,  // outside it
    Scale,   // a corner, or an edge along one axis
    Distort, // a handle with Alt: its corner, or the two of its edge, alone; the box to any convex quad
};

// Around the center of the box under the selection's bounds as the transform began: distorted, scaled, turned
// clockwise, then moved.
struct TransformParams {
    double offsetX{}; // canvas units
    double offsetY{};
    double scaleX{1.0};
    double scaleY{1.0};
    double rotation{};       // radians
    StrokeTransform distort; // canvas units, before the rest: where the corners dragged alone put the box
};

// The selection's transform, a Transform stroke while it lasts. Every pointer move recomputes from the drag's start.
struct TransformState {
    TransformParams params;
    TransformParams start; // as the drag started
    PerspectivePlaneFrame planeFrame;
    SelectionBounds planeBounds;     // tight bounds of the selection in plane space [minP, maxP] x [minQ, maxQ]
    StrokeTransform planeFromSource; // maps original canvas pixels -> plane space (baseQuad^-1 * preTransform)
    std::array<StrokeTransformPoint, 16> planeSourcePQ{}; // 4x4 source sample coords in plane space (for fisheye warp)
    StrokeBezierWarp warpStart;      // Bezier warp snapshot as a warp drag started
    double pointerStartX;            // canvas units
    double pointerStartY;
    TransformDrag drag{};
    PerspectivePlane plane{PerspectivePlane::None};
    std::int8_t handleX{};   // Scale and Distort: -1, 0 or 1 along the box's x axis, where the handle is
    std::int8_t handleY{};
    std::int8_t warpPoint{-1}; // 0..15 when dragging a Bezier warp control point, -1 to move the whole warp
    bool warpActive{};       // true when editing the 4x4 bicubic Bezier warp
    bool planeSourcePQValid{}; // true when `planeSourcePQ` holds valid 4x4 plane-space samples for fisheye warp
    bool wasModified{};      // the canvas's before the transform, put back when canceled
    bool held{};             // begun by a drag with Ctrl held: applied once Ctrl is up and the drag over
};

// A transform's box as a view shows it: the transform in progress, or with Ctrl held the selection's, which a drag
// starts transforming.
struct TransformBox {
    StrokeTransform transform;
    SelectionBounds source;
    StrokeBezierWarp warp;
    StrokeBezierWarp cageWarp; // curved visual cage when transforming on a fisheye perspective plane
    CanvasView view;
    PerspectivePlane plane{PerspectivePlane::None};
    bool hasPerspective{};
};

// A live hue/saturation/contrast (ColorTweak) or Bezier curve levels (Levels) adjustment on the active layer's
// selection, a ColorAdjust stroke while it lasts.
struct ColorAdjustState {
    std::array<std::uint32_t, 256> histLuma{};
    std::array<std::uint32_t, 256> histR{};
    std::array<std::uint32_t, 256> histG{};
    std::array<std::uint32_t, 256> histB{};
    std::array<std::uint32_t, 256> histA{};
    ColorAdjustMode mode{ColorAdjustMode::ColorTweak};
    bool wasModified{}; // the canvas's before the adjustment, put back when canceled
};

// An image pasted into a new layer: uploaded a tile per free upload slot over the updates, then selected, then
// transformed. See PasteUpdate.
struct PasteState {
    std::vector<std::byte> pixels;      // RGBA8 premultiplied, `width` x `height`, rows top to bottom
    std::vector<TileGridPos> remaining; // grid positions not uploaded yet
    std::int64_t x;                     // the canvas texel of its top left pixel
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
    Window window{kWindowInvalid};
    Canvas canvas{kCanvasInvalid}; // kCanvasInvalid: no paste
    Layer layer{kLayerInvalid};
    bool selected;                 // the selection was made around it: the transform comes next
};

// Where the last copy came from, so pasting it puts it back there while the clipboard still holds it.
struct CopyState {
    std::int64_t x; // the canvas texel of its top left pixel
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t sequence; // PlatformClipboardSequence right after it was put there
    bool copied;
};

// A window's client area split in two, again and again: a binary tree whose leaves are panes, each showing the active
// one of its tabs (the canvas views whose `pane` it is).
constexpr std::uint8_t kLayoutNodesMax = 15; // 8 panes and the 7 splits between them

enum struct LayoutSplit : std::uint8_t {
    None,    // a leaf: a pane
    Columns, // `first` left of `second`
    Rows,    // `first` above `second`
};

// A pane's tab strip, auto-shown when hovering the top of a pane with two tabs or more while no stroke or drag is in
// progress, in DIPs. The line between the two sides of a split is one physical pixel; its handle reaches
// kLayoutSplitterGrabDips over both sides.
constexpr float kLayoutTabStripDips = 26.0f;
constexpr int kLayoutSplitterPixels = 1;
constexpr float kLayoutSplitterGrabDips = 3.0f;

struct LayoutNode {
    CanvasViewRect rect;                   // where it lies, its tab strip included; rebuilt with its views' rects
    float share{0.5f};                     // a split: `first`'s part of its width or height, the rest `second`'s
    std::uint8_t first{};                  // a split: its two nodes
    std::uint8_t second{};
    CanvasView active{kCanvasViewInvalid}; // a pane: its tab shown, kCanvasViewInvalid with no tab
    LayoutSplit split{};
};

// nodes[0] is the root, nodes[0, count) in use. A pane with no tab left goes, its sibling taking the split's place.
struct WindowLayout {
    std::array<LayoutNode, kLayoutNodesMax> nodes{};
    CanvasViewRect area{};  // what the panes divide: the UI's dock space middle as of its last frame; empty: all of it
    std::uint8_t count{1};
    std::uint8_t focused{}; // the pane the keyboard, menus and panels act on: WindowCanvasView is its active tab
};

// A left drag of a Color tool: the current color slot takes the color shown under the pointer, sampled once per update
// while it moves.
struct EyedropperState {
    double x;                            // canvas units, the pointer's last
    double y;
    CanvasView view{kCanvasViewInvalid}; // kCanvasViewInvalid: no drag
    bool moved;                          // since the last sample
};

// Where a window shows the brush outline this frame, in physical pixels of its client area. AppWindowFrame sets it,
// the renderer draws it over the canvas, inverting what is below.
struct BrushOutlineState {
    float x;
    float y;
    float radius; // the current tool's brush, or what the stroke paints at right now
    float lineWidth;
    bool shown;
};

// A PNG being exported over the updates: the canvas's root composites at `remaining` are wanted a few at a time, and
// each one current is copied into `pixels`; the file is written once none remain.
struct ExportState {
    std::filesystem::path path;
    std::vector<std::byte> pixels;  // RGBA8 premultiplied, width x height, rows top to bottom
    std::vector<TileKey> remaining; // grid positions (level-0 keys, layer bits zero) not copied yet, row by row
    std::int64_t x;                 // the canvas texel of its top left pixel
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
    Color::Srgb background;        // under everything, as the canvas shows it; alpha 0 leaves the image transparent
    Canvas canvas{kCanvasInvalid}; // kCanvasInvalid while not exporting
    Window window{kWindowInvalid}; // the one it was asked from, which shows its errors
    bool masked;                   // times the selection's coverage; else cropped to what is drawn when `crop`
    bool crop{true};               // false keeps the exact width x height bounds (selection and export zones)
    float ppi{0.0f};               // when > 0, embedded as PNG pHYs resolution metadata
};

// One queued PNG export, started once `AppState::exporting` finishes (for batch-exporting selected export zones).
struct ExportJob {
    std::filesystem::path path;
    std::int64_t x{};
    std::int64_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
    Color::Srgb background;
    Canvas canvas{kCanvasInvalid};
    Window window{kWindowInvalid};
    bool masked{};
    bool crop{true};
    float ppi{0.0f};
};

// An interactive create, move or resize of export zones on `view`.
struct ExportZoneDragState {
    struct SavedPos {
        std::uint32_t id;
        std::int64_t x;
        std::int64_t y;
    };
    std::vector<SavedPos> moved; // original positions of every selected zone being moved
    ExportZone resizeStart;      // original zone being resized
    double startX{};             // canvas units at press
    double startY{};
    double currentX{};           // canvas units at last pointer move
    double currentY{};
    std::uint32_t zoneId{};      // Resize: the zone being resized; Move: the zone pressed
    CanvasView view{kCanvasViewInvalid};
    ExportZoneDragMode mode{};   // None while not dragging
    std::int8_t handleX{};       // -1, 0 or 1 for Resize
    std::int8_t handleY{};
    bool wasModified{};          // canvas.modified before drag started, restored on Escape
    bool movedAny{};             // true once the drag actually changed a zone
};

// An interactive create, move or handle drag of rulers on `view`.
struct RulerDragState {
    struct SavedRuler {
        std::uint32_t id;
        LineRuler line;
        RadialSymmetry radial;
        PerspectiveRuler perspective;
    };
    std::vector<SavedRuler> moved; // original positions of every selected ruler being moved
    std::vector<Ruler> beforeDrag; // full ruler snapshot before drag for ruler undo history
    Ruler handleStart;             // original ruler whose handle is being dragged
    double startX{};               // canvas units at press
    double startY{};
    double currentX{};             // canvas units at last pointer move
    double currentY{};
    std::uint32_t rulerId{};       // Handle: ruler being edited; Move: ruler pressed
    CanvasView view{kCanvasViewInvalid};
    RulerDragMode mode{};          // None while not dragging
    std::uint8_t handleIndex{};    // Line/Axial: 0 = A, 1 = B; Radial: 0 = center, 1 = rotation handle
    bool wasModified{};            // canvas.modified before drag started, restored on Escape
    bool movedAny{};               // true once the drag actually changed a ruler
};

enum struct BenchmarkPhase : std::uint8_t {
    None,
    Paint,     // strokes over a generated scene, until every tile is composited
    Navigate,  // a scripted zoom and pan across it, frame by frame
    Selection, // lasso/rect create, boolean ops, transform drag/apply, color adjust, levels, delete, clear
    Layers,    // new, folder, opacity sweep, blend, hide/show, lock/unlock, move, merge, delete
    History,   // undo and redo bursts
    Edit,      // copy, cut, paste on a painted selection
    Open,      // saved, closed and opened again, until the whole view shows
    Export,    // the whole scene as a PNG
};

struct BenchmarkResult {
    std::string_view name;
    double milliseconds;
};

// debug.benchmark, run over the updates in a tab of its own, closed at the end. Each phase waits for the app to be idle
// before the next starts; the results go to benchmarks.csv beside preferences.json and the statistics window.
struct BenchmarkState {
    std::vector<BenchmarkResult> results;            // the last run's, in phase order
    std::string status;                              // current progress label for the UI progress bar
    std::filesystem::path file;                      // the scene saved, in the temp directory
    std::filesystem::path outputPath;                // optional --benchmark-out override (JSON)
    std::chrono::steady_clock::time_point totalStart;
    std::chrono::steady_clock::time_point phaseStart;
    std::chrono::steady_clock::time_point frameTime; // the last update's while navigating or transforming
    std::chrono::steady_clock::time_point lastProgress; // watchdog: last time a step/phase advanced
    double totalMs{};                                // wall time of the last run
    double frameMax{};                               // milliseconds between two updates while navigating/transforming
    float progress{};                                // [0, 1] overall progress for the UI progress bar
    std::uint32_t step{};                            // strokes painted, frames navigated, or selection sub-steps
    std::uint32_t selectionStep{};                   // sub-step inside BenchmarkPhase::Selection
    std::uint32_t subStep{};                         // sub-step inside Layers / History / Edit phases
    std::uint32_t idleUpdates{};                     // in a row with nothing left to do, see BenchmarkSettled
    Canvas canvas{kCanvasInvalid};
    CanvasView view{kCanvasViewInvalid};
    Window window{kWindowInvalid};
    BenchmarkPhase phase{};
    bool exitOnComplete{};
    bool selectionSubActive{};
    bool subActive{};
    bool cancelRequested{};
    bool finishedDialog{};                           // shows the "Benchmark Finished" dialog until dismissed
    bool finishedOk{};
};

// Owned by the main thread. A canvas id indexes `canvases`, a canvas view id indexes `canvasViews`.
// Pointer and keyboard state is the devices', not any one view's.
struct AppState {
    std::array<WindowState, kWindowMax> windows;
    std::array<CanvasState, kCanvasMax> canvases;
    std::array<CanvasViewState, kCanvasViewMax> canvasViews;
    std::array<WindowLayout, kWindowMax> layouts; // indexed by window
    TileAtlasState atlas;
    SelectionAtlasState selectionAtlas;
    TileTransfersState transfers;
    HistoryPoolState historyPool;
    NavigateState navigate;
    BrushAdjustState brushAdjust;
    std::array<BrushOutlineState, kWindowMax> brushOutlines; // indexed by window
    StrokeState stroke;
    TransformState transform;
    ColorAdjustState colorAdjust;
    PasteState paste;
    CopyState copy;
    TagDragState tagDrag;
    ExportZoneDragState exportZoneDrag;
    RulerDragState rulerDrag;
    std::uint32_t strokeRulerId{};            // ruler id locked for the active stroke, 0 for none
    std::uint8_t strokePerspectiveAxis{0xFF}; // locked perspective axis (0..2), or kPerspectiveAxisNone
    bool strokePerspectivePending{};          // true while awaiting deadzone to auto-detect perspective axis
    double strokeKnotX{};                     // pinned perspective knot (stroke start) in canvas units
    double strokeKnotY{};
    PerspectivePlaneFrame strokeSelectPlane;  // active plane frame during a perspective box selection drag
    EyedropperState eyedropper;
    ExportState exporting;
    std::vector<ExportJob> exportQueue;
    BenchmarkState benchmark;
    ToolsState tools;
    std::chrono::steady_clock::time_point brushCheckTime; // debug builds: when the shaders' files were last looked at
    // The last wheel notch or zoom key, and its view: the steps that follow it quickly join its navigation history
    // step.
    std::chrono::steady_clock::time_point viewStepTime;
    CanvasView viewStepView{kCanvasViewInvalid};
    std::chrono::steady_clock::time_point autosaveTime; // the last autosave, or the launch
    bool autosaveInput{};                               // a key or button since then: something may have changed
    bool exportBackground{true};                        // the export dialog's check box, as last left this run
    std::vector<std::filesystem::path> brushExamples;   // the .mdsl files in brushes/ next to the exe, by name
    KeymapState keymap;                                 // keybinds.json beside preferences.json, else kDefaultBindings
    std::vector<ActionId> recentActions;                // the most recent first, up to kRecentActionsMax
    std::vector<ActionRequest> actionRequests;          // picked by the UI, run by the next AppUpdate
    std::vector<std::filesystem::path> recentFiles; // opened or saved as, the most recent first, up to kRecentFilesMax
    std::vector<OpenFile> openFiles;                // of the windows closed since the exit began, in closing order
    std::string language;                           // the preference, a code of kLanguages or empty for the system's
    WindowCreateInfo windowPlacement; // the last window closed, or the first open at exit; its title unused
    CanvasFilter canvasFilter{CanvasFilter::Lanczos2}; // every view's
    float tileLodBias{0.0f};                           // added to log2(1 / zoom) when picking a view's tile level
    std::uint32_t vramBudgetMb{kVramBudgetDefaultMb};           // user VRAM budget for color + selection tile pools
    std::uint32_t diskCacheBudgetMb{kDiskCacheBudgetDefaultMb}; // user QOI disk cache budget (MiB)
    std::uint32_t historyVramBudgetMb{kHistoryVramBudgetDefaultMb}; // user VRAM budget for undo/redo history store (MiB)
    std::uint32_t historyDiskBudgetMb{kHistoryDiskBudgetDefaultMb}; // user QOI disk spill budget for undo/redo (MiB)
    TileTransferSlot tileTransferSlots{kTileTransferSlotsDefault}; // preference: transfer ring slots (restart required)
    TileTransferSlot tileUploadsPerFrame{16};                      // max GPU tile uploads per frame (DIRECT + COPY)
    std::uint32_t gpuVramMb{};                                  // detected dedicated GPU VRAM in MiB (0 if unknown)
    std::uint32_t systemRamMb{};                                // detected system physical RAM in MiB (0 if unknown)
    bool transparentWindow{false};                     // preference: DirectComposition alpha window (restart required)
    bool transparentWindowActive{false};               // active mode captured at startup
    bool vsync{true};                                  // preference: Present(1, 0) vs uncapped Present(0, ALLOW_TEARING)
    std::uint32_t maxFps{0};                           // preference: render FPS cap (0 = unlimited, 30..360)
    float zoomDefault{1.0f};                           // the zoom a new or reset view takes
    bool zoomDefaultTargetDpi{false};                  // reset/default zoom uses target canvas DPI instead of pixel zoom
    float zoomMin{kViewportZoomMin};                   // the settings' limits of every view
    float zoomMax{kViewportZoomMax};
    float canvasDpi{kCanvasDpiDefault};                // target canvas DPI for physical scale and grid density
    float displayPpi{0.0f};                            // calibrated physical monitor PPI; 0 = auto (96 * dpiScale)
    // Shared by every window. Bumped at the start of a frame, right before the views report their visible
    // tile grid positions, so a tile with an older `visibleFrame` is shown nowhere.
    double pointerTime; // the last pointer event's
    std::uint32_t frame;
    float pointerX;     // last pointer position, client-area physical pixels of the window it moved in
    float pointerY;
    float pointerPressure;
    float pointerTiltX;
    float pointerTiltY;
    KeyMod keyMods;         // as of the last key event
    std::uint8_t selectionDash; // the selection outline's 8-pixel dash phase, [0, 7]
    bool spaceDown;
    bool busy;              // AppBusy as of the last update: every window with a canvas presents each vsync
    bool modal;                // a dialog is up: its message loop still delivers events, which are dropped
    bool reopenFiles{true};    // the setting: a launch without files opens `openFiles`
    bool debugClearTilePool{}; // requested by debug UI; executed outside Submit in AppUpdate
    bool debugClearDiskCache{};
};

extern AppState gAppState;

[[nodiscard]] Result<void> AppInit(AppInitInfo initInfo) noexcept;
[[nodiscard]] Result<void> AppEvent(Event event) noexcept;
// The renderer is about to draw this window: last chance to update what it shows. Runs inside the
// renderer's submit, so it must not create or destroy windows.
void AppWindowFrame(Window window) noexcept;
// Once per main loop iteration, outside any submit: runs the actions the UI picked.
[[nodiscard]] Result<void> AppUpdate() noexcept;
// Heavy per-frame render prep (tile visibility, stroke/history sync, tile streaming). Call only when a window is ready
// to submit a frame.
void AppRender() noexcept;
// Recomputes color and selection tile pool atlas limits from `gAppState.vramBudgetMb`.
void AppVramBudgetApply() noexcept;
// Milliseconds until the next timed update (such as the selection outline's dash step), or std::nullopt when none is
// active and the main loop can wait indefinitely for input.
[[nodiscard]] std::optional<std::uint32_t> AppWaitTimeoutMs() noexcept;
void AppTerminate() noexcept;

// The view the keyboard, menus and panels act on: the active tab of the window's focused pane; kCanvasViewInvalid when
// that pane has none.
[[nodiscard]] CanvasView AppWindowView(Window window) noexcept;
// The panes' and views' rects from the window's client area.
void AppLayoutUpdate(Window window) noexcept;
// The views of the pane, by tab order, at most kCanvasViewMax.
[[nodiscard]] std::uint32_t AppPaneTabs(Window window, std::uint8_t pane,
                                        std::span<CanvasView, kCanvasViewMax> tabs) noexcept;
// The canvas's name as titles and tabs show it, with a * once modified.
[[nodiscard]] std::string AppCanvasTitle(Canvas canvas) noexcept;

// Each opens the canvas in a new tab of the window's focused pane; a file already open gets a view of its canvas, or
// that view when this window has one. Canceling any dialog is not an error. Failures are shown to the user, then
// returned.
[[nodiscard]] Result<void> AppCanvasNew(Window window) noexcept;
[[nodiscard]] Result<void> AppCanvasOpen(Window window) noexcept;
// A file of `recentFiles`; one that does not open leaves the list.
[[nodiscard]] Result<void> AppCanvasOpenRecent(Window window, std::size_t index) noexcept;
// Asks for a file when the canvas has none.
[[nodiscard]] Result<void> AppCanvasSave(Window window) noexcept;
[[nodiscard]] Result<void> AppCanvasSaveAs(Window window) noexcept;
// The user asked to close the window: destroys it once unsaved changes are saved or discarded.
[[nodiscard]] Result<void> AppWindowClose(Window window) noexcept;
// Closes every window the same way, stopping at the first the user keeps open.
[[nodiscard]] Result<void> AppQuit() noexcept;

// The window's canvas undoes or redoes one more stroke, once no stroke is on it and the tiles are loaded.
[[nodiscard]] Result<void> AppUndo(Window window) noexcept;
[[nodiscard]] Result<void> AppRedo(Window window) noexcept;

// On the window's canvas, each one undo step: deleting, hiding and blend mode act on the selected layers
// (LayersSelected), the others on the active one. What the canvas refuses (a merge, a stroke or undo steps in progress,
// or an op the layer does not allow) does nothing.
// A new layer, or folder, right above the active layer, which it becomes.
void AppLayerNew(Window window, bool folder) noexcept;
void AppLayerDelete(Window window) noexcept;
// Merges the active layer down, or the active folder into one layer; the result becomes active once done.
void AppLayerMerge(Window window) noexcept;
// Past the next layer or folder above, or below: into and out of folders one step at a time.
void AppLayerMove(Window window, bool up) noexcept;
// The next layer or folder above, or below, becomes active and the only one selected. No undo step.
void AppLayerSelect(Window window, bool up) noexcept;
void AppLayerToggleHidden(Window window) noexcept;
void AppLayerToggleLocked(Window window) noexcept;
void AppLayerBlendMode(Window window, BlendMode blendMode) noexcept;
// The blend mode after the active layer's, or before it, wrapping around.
void AppLayerBlendModeCycle(Window window, bool next) noexcept;

// On the window's canvas, outside history. A new tag is checked; nothing when all kTagMax exist.
void AppTagNew(Window window) noexcept;
void AppTagRename(Window window, std::uint32_t tag, const char* name) noexcept;
void AppTagHue(Window window, std::uint32_t tag, float hue) noexcept;
// Once the user confirms: the tag leaves every tile and its id is free for the next new tag. No undo.
void AppTagDelete(Window window, std::uint32_t tag) noexcept;

// Export zones on the window's canvas, outside history.
void AppExportZoneNew(Window window, bool fromSelection = false) noexcept;

// Sets the active transform's perspective plane (None = 2D, or XY/XZ/YZ ground-truth plane in the active rig).
void AppTransformSetPlane(Window window, PerspectivePlane plane) noexcept;
// Toggles bicubic Bezier warp mode on the active transform.
void AppTransformToggleWarp(Window window) noexcept;

// Snaps a canvas point `(x, y)` on `view` to the canvas's rulers when `canvas.rulerSnap` is enabled.
// When `lockedId != 0`, snaps directly to that ruler regardless of distance (used during an active stroke).
[[nodiscard]] RulerSnap AppRulerSnapForView(CanvasView view, double x, double y,
                                            std::uint32_t lockedId = 0) noexcept;

// Creates a new perspective ruler centered in `window`'s active view using the current tool's perspective settings.
void AppRulerPerspectiveCreate(Window window) noexcept;
// Cycles the active perspective ruler's locked axis (`delta < 0` previous, `delta > 0` next, through Auto + enabled VPs).
void AppRulerPerspectiveCycleAxis(Window window, int delta) noexcept;
// Returns the currently active enabled perspective ruler on `canvas` (selected one first, otherwise last enabled), or
// nullptr if none exists.
[[nodiscard]] Ruler* AppActivePerspectiveRuler(CanvasState& canvas) noexcept;
[[nodiscard]] const Ruler* AppActivePerspectiveRuler(const CanvasState& canvas) noexcept;
// Separate ruler undo/redo stack (only active when the Ruler tool is selected).
void AppRulerHistoryPush(CanvasState& canvas, std::vector<Ruler> before) noexcept;
void AppRulerUndo(Window window) noexcept;
void AppRulerRedo(Window window) noexcept;

// A left drag picks a color rather than paints or selects: the current tool is a Color tool, or a Layer tool in paint
// mode (not erasing) while a tool.eyedropper binding is held.
[[nodiscard]] bool AppEyedropperActive() noexcept;

// Why `action` with `arg` would do nothing in `window` right now, Text::Count_ when it would run. The search and the
// menus show it greyed out with the reason.
[[nodiscard]] Text ActionBlocked(Window window, ActionId action, std::uint32_t arg) noexcept;

// Borderless over the window's monitor, or back to how it was.
[[nodiscard]] Result<void> AppToggleFullscreen(Window window) noexcept;

// The default/reset zoom for a window with `dpiScale`: either `zoomDefault` (pixel mode) or 1:1 physical size at
// `canvasDpi` (target DPI mode), clamped to [zoomMin, zoomMax].
[[nodiscard]] float AppZoomDefault(float dpiScale) noexcept;

// The lowest zoom whose tiles the tile atlas holds at the window's size. Lower is allowed, but shows only part of them.
[[nodiscard]] float AppZoomSupported(Window window) noexcept;

// The window's selection and the active layer's pixels under it follow handles over the canvas until applied, as one
// undo step, or canceled.
[[nodiscard]] Result<void> AppTransformMode(Window window) noexcept;
void AppTransformEnd(bool apply) noexcept;
[[nodiscard]] bool AppTransforming() noexcept;
[[nodiscard]] std::optional<TransformBox> AppTransformBox(Window window) noexcept;

// Adjusts hue/saturation/contrast (ColorTweak) or levels via Bezier curve (Levels) of the active layer's pixels inside
// the selection, with live GPU preview, until applied as one undo step or canceled.
[[nodiscard]] Result<void> AppColorAdjustMode(Window window, ColorAdjustMode mode) noexcept;
void AppColorAdjustEnd(bool apply) noexcept;
[[nodiscard]] bool AppColorAdjusting() noexcept;

} // namespace Midori
