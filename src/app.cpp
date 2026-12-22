#include "midori/app.hpp"

#include "midori/arena.hpp"
#include "midori/embed/round_mdsl.h"
#include "midori/graphics.hpp"
#include "midori/history.hpp"
#include "midori/job.hpp"
#include "midori/layer.hpp"
#include "midori/log.hpp"
#include "midori/preferences.hpp"
#include "midori/stroke.hpp"
#include "midori/tag.hpp"
#include "midori/text.hpp"
#include "midori/tile.hpp"
#include "midori/ui.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <string_view>
#include <system_error>

#include <tracy/Tracy.hpp>

#include "midori/version.h"

namespace Midori {

AppState gAppState{};

namespace {

// Navigation steps each view keeps.
constexpr std::size_t kNavigationHistoryMax = 256;

// Pointer travel, in DIPs, that doubles or halves the zoom.
constexpr float kZoomDragDips = 200.0f;
constexpr float kRotateSnap = std::numbers::pi_v<float> / 12.0f; // 15 degrees
// Wheel notches that double or halve the zoom.
constexpr float kWheelZoomNotches = 4.0f;
// Wheel notches and zoom keys this close after the last one join its navigation history step.
constexpr std::chrono::milliseconds kViewStepMerge{600};
// One pixel of the selection outline's 8-pixel dash cycle.
constexpr std::chrono::milliseconds kSelectionDashStep{100};
// brush.larger and brush.smaller multiply or divide the size by it.
constexpr float kBrushSizeStep = 1.25f;
// How often, at most, a modified canvas is written to the recovery folder.
constexpr std::chrono::minutes kAutosaveInterval{3};

constexpr std::string_view kCanvasTypeName = MIDORI_NAME " canvas";
constexpr std::string_view kCanvasExtension = "mori";

static_assert(kCanvasViewMax >= kWindowMax, "a window without a view always finds a free one");

[[nodiscard]] CanvasView WindowCanvasView(Window window) noexcept {
    return AppWindowView(window);
}

[[nodiscard]] bool CanvasShownElsewhere(Canvas canvas, CanvasView view) noexcept {
    return std::ranges::any_of(gAppState.canvasViews, [canvas, view](const CanvasViewState& other) {
        return other.id != kCanvasViewInvalid && other.id != view && other.canvas == canvas;
    });
}

[[nodiscard]] bool CanvasShownOutside(Canvas canvas, Window window) noexcept {
    return std::ranges::any_of(gAppState.canvasViews, [canvas, window](const CanvasViewState& other) {
        return other.id != kCanvasViewInvalid && other.window != window && other.canvas == canvas;
    });
}

// The focused view's canvas, or the app's name alone.
void WindowTitleUpdate(Window window) noexcept {
    if (!WindowGetState(window)) {
        return;
    }
    const CanvasView view = WindowCanvasView(window);
    const std::string title =
        view == kCanvasViewInvalid
            ? std::string(MIDORI_NAME)
            : std::format("{} - {}", AppCanvasTitle(gAppState.canvasViews[view].canvas), MIDORI_NAME);
    if (const auto res = WindowSetTitle(window, title); !res) {
        MIDORI_LOG_ERROR("WindowSetTitle failed: {}", ErrorMessage(res.error()));
    }
}

// The last node takes the place of `node`, which nothing names any more.
void LayoutNodeRemove(Window window, std::uint8_t node) noexcept {
    WindowLayout& layout = gAppState.layouts[window];
    const auto last = static_cast<std::uint8_t>(layout.count - 1);
    if (node != last) {
        layout.nodes[node] = layout.nodes[last];
        for (std::uint8_t i = 0; i < last; ++i) {
            LayoutNode& other = layout.nodes[i];
            if (other.split != LayoutSplit::None) {
                other.first = other.first == last ? node : other.first;
                other.second = other.second == last ? node : other.second;
            }
        }
        for (CanvasViewState& view : gAppState.canvasViews) {
            if (view.id != kCanvasViewInvalid && view.window == window && view.pane == last) {
                view.pane = node;
            }
        }
        layout.focused = layout.focused == last ? node : layout.focused;
    }
    --layout.count;
}

// A pane with no tab gives its split's place to its sibling. The root pane stays.
void LayoutPaneCollapse(Window window, std::uint8_t pane) noexcept {
    WindowLayout& layout = gAppState.layouts[window];
    if (pane == 0) {
        return;
    }
    std::uint8_t parent = 0;
    while (layout.nodes[parent].split == LayoutSplit::None
           || (layout.nodes[parent].first != pane && layout.nodes[parent].second != pane)) {
        ++parent;
        MIDORI_ASSERT(parent < layout.count, "pane {} of window {} has no parent", pane, window);
    }
    const std::uint8_t sibling =
        layout.nodes[parent].first == pane ? layout.nodes[parent].second : layout.nodes[parent].first;
    layout.nodes[parent] = layout.nodes[sibling];
    for (CanvasViewState& view : gAppState.canvasViews) {
        if (view.id != kCanvasViewInvalid && view.window == window && view.pane == sibling) {
            view.pane = parent;
        }
    }
    if (layout.focused == pane || layout.focused == sibling) {
        layout.focused = parent;
    }
    // While a split's two nodes remain, `focused` names a leaf: the parent took the sibling's place.
    while (layout.nodes[layout.focused].split != LayoutSplit::None) {
        layout.focused = layout.nodes[layout.focused].first;
    }
    LayoutNodeRemove(window, std::max(pane, sibling));
    LayoutNodeRemove(window, std::min(pane, sibling));
}

// The view's pane shows it and takes the focus.
void ViewActivate(CanvasView view) noexcept {
    const CanvasViewState& state = gAppState.canvasViews[view];
    WindowLayout& layout = gAppState.layouts[state.window];
    layout.nodes[state.pane].active = view;
    layout.focused = state.pane;
    WindowTitleUpdate(state.window);
}

// A new tab at the end of the pane, shown and focused. kCanvasViewInvalid when every view is taken.
[[nodiscard]] CanvasView ViewTabAdd(Window window, std::uint8_t pane, Canvas canvas,
                                    const Viewport& viewport) noexcept {
    AppState& app = gAppState;
    const auto free = std::ranges::find(app.canvasViews, kCanvasViewInvalid, &CanvasViewState::id);
    if (free == app.canvasViews.end()) {
        MIDORI_LOG_ERROR("all {} canvas views are in use", kCanvasViewMax);
        return kCanvasViewInvalid;
    }
    const auto view = static_cast<CanvasView>(free - app.canvasViews.begin());
    std::array<CanvasView, kCanvasViewMax> tabs{};
    *free = CanvasViewState{
        .viewport = viewport,
        .rect = {},
        .id = view,
        .canvas = canvas,
        .window = window,
        .pane = pane,
        .tab = static_cast<std::uint8_t>(AppPaneTabs(window, pane, tabs)),
    };
    ViewActivate(view);
    return view;
}

// Out of its pane: the tabs after it move left, the pane shows the one now in its place or the last, and a pane left
// with none goes.
void ViewTabRemove(CanvasView view) noexcept {
    const CanvasViewState& state = gAppState.canvasViews[view];
    const Window window = state.window;
    const std::uint8_t pane = state.pane;
    std::array<CanvasView, kCanvasViewMax> tabs{};
    const std::uint32_t count = AppPaneTabs(window, pane, tabs);
    CanvasView shown = kCanvasViewInvalid;
    for (std::uint32_t i = state.tab + 1; i < count; ++i) {
        --gAppState.canvasViews[tabs[i]].tab;
    }
    if (count > 1) {
        shown = tabs[state.tab + 1u < count ? state.tab + 1u : state.tab - 1u];
    }
    WindowLayout& layout = gAppState.layouts[window];
    if (layout.nodes[pane].active == view) {
        layout.nodes[pane].active = shown;
    }
    gAppState.canvasViews[view].window = kWindowInvalid;
    if (count == 1) {
        LayoutPaneCollapse(window, pane);
    }
}

// The node and what it holds over `area`: a split's two sides around its handle, or a pane's active view filling the
// whole pane (its tab strip overlays the top on hover).
void LayoutLay(Window window, std::uint8_t index, CanvasViewRect area) noexcept {
    LayoutNode& node = gAppState.layouts[window].nodes[index];
    node.rect = area;
    if (node.split == LayoutSplit::None) {
        if (node.active == kCanvasViewInvalid) {
            return;
        }
        gAppState.canvasViews[node.active].rect = area;
        return;
    }
    const int gap = kLayoutSplitterPixels;
    const bool columns = node.split == LayoutSplit::Columns;
    const int room = std::max((columns ? area.width : area.height) - gap, 0);
    const int first = std::clamp(static_cast<int>(std::lround(static_cast<float>(room) * node.share)), 0, room);
    CanvasViewRect a = area;
    CanvasViewRect b = area;
    if (columns) {
        a.width = first;
        b.x = area.x + first + gap;
        b.width = room - first;
    } else {
        a.height = first;
        b.y = area.y + first + gap;
        b.height = room - first;
    }
    const std::uint8_t firstNode = node.first;
    const std::uint8_t secondNode = node.second;
    LayoutLay(window, firstNode, a);
    LayoutLay(window, secondNode, b);
}

// The pane holding the client-area point, the focused one when none does.
[[nodiscard]] std::uint8_t LayoutPaneAt(Window window, float x, float y) noexcept {
    const WindowLayout& layout = gAppState.layouts[window];
    for (std::uint8_t i = 0; i < layout.count; ++i) {
        const LayoutNode& node = layout.nodes[i];
        if (node.split == LayoutSplit::None && x >= static_cast<float>(node.rect.x)
            && x < static_cast<float>(node.rect.x + node.rect.width) && y >= static_cast<float>(node.rect.y)
            && y < static_cast<float>(node.rect.y + node.rect.height)) {
            return i;
        }
    }
    return layout.focused;
}

// The shown view under the pointer in the window it last moved in, else the window's focused one.
[[nodiscard]] CanvasView WindowViewUnderPointer(Window window) noexcept {
    const CanvasView view =
        gAppState.layouts[window].nodes[LayoutPaneAt(window, gAppState.pointerX, gAppState.pointerY)].active;
    return view == kCanvasViewInvalid ? WindowCanvasView(window) : view;
}

// A canvas nobody can see is gone: its unsaved changes were saved or discarded before, see
// CanvasViewReleaseConfirmed.
void CanvasViewDetach(CanvasView view) noexcept {
    ZoneScopedN("CanvasViewDetach");
    CanvasViewState& viewState = gAppState.canvasViews[view];
    const Canvas canvas = viewState.canvas;
    const Window window = viewState.window;
    ViewTabRemove(view);
    viewState = {};
    WindowTitleUpdate(window);
    if (gAppState.navigate.view == view) {
        gAppState.navigate = {};
    }
    if (gAppState.brushAdjust.view == view) {
        gAppState.brushAdjust = {};
    }
    if (gAppState.eyedropper.view == view) {
        gAppState.eyedropper = {};
    }
    if (gAppState.exportZoneDrag.view == view) {
        gAppState.exportZoneDrag = {};
    }
    if (gAppState.rulerDrag.view == view) {
        gAppState.rulerDrag = {};
    }
    if (gAppState.stroke.view == view) {
        gAppState.strokeRulerId = 0;
        gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
        gAppState.strokePerspectivePending = false;
        gAppState.strokeSelectPlane = {};
        StrokeRelease();
    }
    if (!CanvasShownElsewhere(canvas, kCanvasViewInvalid)) {
        CanvasDestroy(canvas);
    }
}

[[nodiscard]] std::string CanvasName(const CanvasState& canvas) noexcept {
    return canvas.path.empty() ? std::string(TextGet(Text::Untitled)) : PathUtf8(canvas.path.filename());
}

// The windows whose focused view shows the canvas.
void CanvasTitlesUpdate(Canvas canvas) noexcept {
    ZoneScopedN("CanvasTitlesUpdate");
    for (Window window = 0; window < kWindowMax; ++window) {
        if (const CanvasView view = WindowCanvasView(window);
            view != kCanvasViewInvalid && gAppState.canvasViews[view].canvas == canvas) {
            WindowTitleUpdate(window);
        }
    }
}

// The titles show the * while the canvas has unsaved changes.
void CanvasEdited(Canvas canvas, bool wasModified) noexcept {
    if (wasModified != gAppState.canvases[canvas].modified) {
        CanvasTitlesUpdate(canvas);
    }
}

// Null when the window shows no canvas.
[[nodiscard]] CanvasState* WindowCanvas(Window window) noexcept {
    const CanvasView view = WindowCanvasView(window);
    return view == kCanvasViewInvalid ? nullptr : &gAppState.canvases[gAppState.canvasViews[view].canvas];
}

// Gives each of `layers` its `after`, as one undo step; stops at the first the canvas refuses.
void LayersPropertiesEdit(CanvasState& canvas, std::span<const Layer> layers,
                          std::span<const LayerProperties> after) noexcept {
    const bool wasModified = canvas.modified;
    std::vector<LayerProperties> before;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const LayerProperties previous = LayerPropertiesGet(canvas, layers[i]);
        if (!LayerPropertiesSet(canvas.id, layers[i], after[i])) {
            break;
        }
        before.push_back(previous);
    }
    LayerPropertiesCommit(canvas.id, layers.first(before.size()), before);
    CanvasEdited(canvas.id, wasModified);
}

// The window shows `canvas`: its view there when it has one, else a new tab of the focused pane at a fresh viewport.
// Error::CanvasViewLimitReached when every view is taken; a canvas no view shows then is destroyed.
[[nodiscard]] Result<void> WindowShowCanvas(Window window, Canvas canvas) noexcept {
    ZoneScopedN("WindowShowCanvas");
    for (const CanvasViewState& view : gAppState.canvasViews) {
        if (view.id != kCanvasViewInvalid && view.window == window && view.canvas == canvas) {
            ViewActivate(view.id);
            return {};
        }
    }
    const auto windowState = WindowGetState(window);
    const float dpiScale = windowState ? windowState->dpiScale : 1.0f;
    const float zoom = AppZoomDefault(dpiScale);
    if (ViewTabAdd(window, gAppState.layouts[window].focused, canvas, Viewport{.zoomX = zoom, .zoomY = zoom})
        == kCanvasViewInvalid) {
        if (!CanvasShownElsewhere(canvas, kCanvasViewInvalid)) {
            CanvasDestroy(canvas);
        }
        return std::unexpected(Error::CanvasViewLimitReached);
    }
    return {};
}

// Dialogs run their own message loop; AppEvent drops what arrives meanwhile.
[[nodiscard]] DialogChoice AppAskSave(Window window, std::string_view name) noexcept {
    ZoneScopedN("AppAskSave");
    const std::string instruction = TextFormat(Text::AskSave, std::string(name).c_str());
    gAppState.modal = true;
    const DialogChoice choice = DialogAsk(DialogAskInfo{
        .title = MIDORI_NAME,
        .instruction = instruction,
        .content = TextGet(Text::AskSaveContent),
        .yes = TextGet(Text::AskSaveYes),
        .no = TextGet(Text::AskSaveNo),
        .window = window,
    });
    gAppState.modal = false;
    return choice;
}

void AppError(Window window, std::string_view instruction, Error error) noexcept {
    ZoneScopedN("AppError");
    const std::string content = TextFormat(Text::ErrorReason, std::string(ErrorMessage(error)).c_str());
    gAppState.modal = true;
    DialogError(window, MIDORI_NAME, instruction, content);
    gAppState.modal = false;
}

[[nodiscard]] Result<std::filesystem::path> AppFileDialog(Window window, bool save,
                                                          const std::filesystem::path& initial) noexcept {
    ZoneScopedN("AppFileDialog");
    const DialogFileInfo info{
        .initial = initial,
        .typeName = kCanvasTypeName,
        .extension = kCanvasExtension,
        .window = window,
    };
    gAppState.modal = true;
    auto path = save ? DialogFileSave(info) : DialogFileOpen(info);
    gAppState.modal = false;
    if (!path) {
        AppError(window, TextGet(Text::ErrorFileDialog), path.error());
    }
    return path;
}

// First in the recent files, once.
void RecentFilesAdd(const std::filesystem::path& path) noexcept {
    std::vector<std::filesystem::path>& recent = gAppState.recentFiles;
    std::erase(recent, path);
    recent.insert(recent.begin(), path);
    if (recent.size() > kRecentFilesMax) {
        recent.resize(kRecentFilesMax);
    }
}

[[nodiscard]] std::size_t WindowOpenCount() noexcept {
    std::size_t count = 0;
    for (Window window = 0; window < kWindowMax; ++window) {
        count += WindowGetState(window).has_value();
    }
    return count;
}

// Kept for the next run, which opens its first window there.
void WindowPlacementKeep(Window window) noexcept {
    if (const auto placement = WindowGetPlacement(window)) {
        gAppState.windowPlacement = *placement;
    }
}

// True once the canvas is on disk, false when the user canceled. Failures were shown to the user.
[[nodiscard]] Result<bool> CanvasSaveWithDialogs(Window window, Canvas canvas, bool saveAs) noexcept {
    ZoneScopedN("CanvasSaveWithDialogs");
    const CanvasState& state = gAppState.canvases[canvas];
    if (!saveAs && state.file.env && state.recovered.empty()) {
        if (const auto res = CanvasSave(canvas); !res) {
            AppError(window, TextFormat(Text::ErrorSave, CanvasName(state).c_str()), res.error());
            return std::unexpected(res.error());
        }
        CanvasTitlesUpdate(canvas);
        return true;
    }

    std::filesystem::path initial = state.path;
    if (initial.empty()) {
        initial = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(TextGet(Text::Untitled))));
        initial.replace_extension(kCanvasExtension);
    }
    const auto path = AppFileDialog(window, true, initial);
    if (!path) {
        return std::unexpected(path.error());
    }
    if (path->empty()) {
        return false;
    }
    if (const auto res = CanvasSaveAs(canvas, *path); !res) {
        AppError(window, TextFormat(Text::ErrorSave, PathUtf8(path->filename()).c_str()), res.error());
        return std::unexpected(res.error());
    }
    RecentFilesAdd(*path);
    CanvasTitlesUpdate(canvas);
    return true;
}

// Before `view` stops showing its canvas. False when the user cancels, or the save they asked for did not
// happen.
[[nodiscard]] bool CanvasViewReleaseConfirmed(CanvasView view) noexcept {
    ZoneScopedN("CanvasViewReleaseConfirmed");
    const Window window = gAppState.canvasViews[view].window;
    const Canvas canvas = gAppState.canvasViews[view].canvas;
    if (!gAppState.canvases[canvas].modified || CanvasShownElsewhere(canvas, view)) {
        return true;
    }
    switch (AppAskSave(window, CanvasName(gAppState.canvases[canvas]))) {
        case DialogChoice::Yes: {
            const auto saved = CanvasSaveWithDialogs(window, canvas, false);
            return saved && *saved;
        }
        case DialogChoice::No:
            return true;
        case DialogChoice::Cancel:
            return false;
    }
    return false;
}

[[nodiscard]] Result<void> WindowCanvasSave(Window window, bool saveAs) noexcept {
    ZoneScopedN("WindowCanvasSave");
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return {};
    }
    if (const auto saved = CanvasSaveWithDialogs(window, gAppState.canvasViews[view].canvas, saveAs); !saved) {
        return std::unexpected(saved.error());
    }
    return {};
}

// The file in a tab of the window, see WindowShowCanvas. Failures are shown to the user.
[[nodiscard]] Result<void> WindowOpenFile(Window window, const std::filesystem::path& path) noexcept {
    ZoneScopedN("WindowOpenFile");
    // Already open, and so locked: show that canvas.
    std::error_code ec;
    Canvas opened = kCanvasInvalid;
    for (const CanvasState& canvas : gAppState.canvases) {
        if (canvas.id != kCanvasInvalid && !canvas.path.empty() && std::filesystem::equivalent(canvas.path, path, ec)) {
            opened = canvas.id;
            break;
        }
    }
    if (opened == kCanvasInvalid) {
        const auto canvas = CanvasOpen(path);
        if (!canvas) {
            AppError(window, TextFormat(Text::ErrorOpen, PathUtf8(path.filename()).c_str()), canvas.error());
            return std::unexpected(canvas.error());
        }
        opened = *canvas;
    }
    if (const auto shown = WindowShowCanvas(window, opened); !shown) {
        AppError(window, TextFormat(Text::ErrorOpen, PathUtf8(path.filename()).c_str()), shown.error());
        return shown;
    }
    RecentFilesAdd(path);
    return {};
}

struct ViewPoint {
    float x;
    float y;
};

// Client-area physical pixels to view DIPs around the view center, floored to a whole pixel like the
// renderer's projection.
[[nodiscard]] ViewPoint ViewPointFromPointer(const CanvasViewRect& rect, float dpiScale, float pointerX,
                                             float pointerY) noexcept {
    const float centerX = static_cast<float>(rect.x) + std::floor(static_cast<float>(rect.width) * 0.5f);
    const float centerY = static_cast<float>(rect.y) + std::floor(static_cast<float>(rect.height) * 0.5f);
    return ViewPoint{.x = (pointerX - centerX) / dpiScale, .y = (pointerY - centerY) / dpiScale};
}

[[nodiscard]] NavigateMode NavigateModeFromMods(KeyMod keyMods) noexcept {
    if (HasAnyFlag(keyMods, KeyMod::Ctrl)) {
        return NavigateMode::Zoom;
    }
    if (HasAnyFlag(keyMods, KeyMod::Shift)) {
        return NavigateMode::Rotate;
    }
    return NavigateMode::Pan;
}

// The canvas point under the last pointer position.
[[nodiscard]] Result<StrokePoint> CanvasPointUnderPointer(CanvasView view, float pressure) noexcept {
    ZoneScopedN("CanvasPointUnderPointer");
    const CanvasViewState& viewState = gAppState.canvasViews[view];
    const auto windowState = WindowGetState(viewState.window);
    if (!windowState) {
        return std::unexpected(windowState.error());
    }
    const ViewPoint point =
        ViewPointFromPointer(viewState.rect, windowState->dpiScale, gAppState.pointerX, gAppState.pointerY);
    // Moving the view by minus the point's offset brings the canvas point under it to the center.
    const Viewport under = ViewportMove(viewState.viewport, -point.x, -point.y);
    return StrokePoint{.x = under.posX,
                       .y = under.posY,
                       .time = gAppState.pointerTime,
                       .pressure = pressure,
                       .tiltX = gAppState.pointerTiltX,
                       .tiltY = gAppState.pointerTiltY};
}

// Starts a frame: the windows' layouts are laid out, the root folder tiles any shown view overlaps get the new frame as
// `visibleFrame`, and the grid positions there where a layer has a tile become the canvas's composite wants. Layer
// tiles are wanted by the composites that need them. A rotated view marks the tiles of its bounding box.
struct VisibleCellSlot {
    TileKey gridPos{};
    std::uint32_t gen{};
    std::uint8_t mipMask{}; // bit m: root mip m is Loaded at gridPos
    std::uint8_t flags{};   // bit 0: hasRoot0, bit 1: root0Dirty, bit 2: root0Evicted, bit 3: hasShownChild
};

constexpr std::uint8_t kVisibleHasRoot0 = 1u << 0;
constexpr std::uint8_t kVisibleRoot0Dirty = 1u << 1;
constexpr std::uint8_t kVisibleRoot0Evicted = 1u << 2;
constexpr std::uint8_t kVisibleHasShownChild = 1u << 3;

[[nodiscard]] TileMip DrawnLevelFromMask(std::uint8_t mipMask, TileMip viewLevel) noexcept {
    for (int distance = 0; distance < kTileMipMax; ++distance) {
        const int lower = static_cast<int>(viewLevel) - distance;
        if (lower >= 0 && (mipMask & (1u << lower)) != 0) {
            return static_cast<TileMip>(lower);
        }
        const int upper = static_cast<int>(viewLevel) + distance;
        if (upper < kTileMipMax && (mipMask & (1u << upper)) != 0) {
            return static_cast<TileMip>(upper);
        }
    }
    return kTileMipMax;
}

void TilesMarkVisible() noexcept {
    ZoneScopedN("TilesMarkVisible");
    const std::uint32_t frame = ++gAppState.frame;
    TileAtlasVisibleClear();
    for (Window window = 0; window < kWindowMax; ++window) {
        AppLayoutUpdate(window);
    }
    for (CanvasState& canvas : gAppState.canvases) {
        canvas.compositeWants.clear();
    }

    // Generation-stamped scratch table (reused across frames, zero per-frame allocations or clears) so we
    // resolve drawn fallback mips and deduplicate dirty/missing composite wants without touching tileIndices.
    static std::vector<VisibleCellSlot> cellSlots(4096);
    static std::vector<std::uint32_t> touchedSlots;
    static std::vector<std::uint32_t> fallbackRootTiles;
    static std::uint32_t cellGen = 0;

    const auto hashGridPos = [](TileKey gridPos, std::size_t mask) noexcept -> std::size_t {
        return static_cast<std::size_t>((gridPos * 0x9E3779B97F4A7C15ull) >> 32) & mask;
    };
    const auto cellGetOrInsert = [&](TileKey gridPos) noexcept -> VisibleCellSlot& {
        if ((touchedSlots.size() + 1) * 2 >= cellSlots.size()) {
            const std::size_t newSize = cellSlots.size() * 2;
            const std::size_t newMask = newSize - 1;
            std::vector<VisibleCellSlot> next(newSize);
            for (std::uint32_t& slotIdx : touchedSlots) {
                const VisibleCellSlot& oldSlot = cellSlots[slotIdx];
                std::size_t idx = hashGridPos(oldSlot.gridPos, newMask);
                while (next[idx].gen == cellGen) {
                    idx = (idx + 1) & newMask;
                }
                next[idx] = oldSlot;
                slotIdx = static_cast<std::uint32_t>(idx);
            }
            cellSlots.swap(next);
        }
        const std::size_t mask = cellSlots.size() - 1;
        std::size_t idx = hashGridPos(gridPos, mask);
        while (cellSlots[idx].gen == cellGen && cellSlots[idx].gridPos != gridPos) {
            idx = (idx + 1) & mask;
        }
        VisibleCellSlot& slot = cellSlots[idx];
        if (slot.gen != cellGen) {
            slot = VisibleCellSlot{.gridPos = gridPos, .gen = cellGen, .mipMask = 0, .flags = 0};
            touchedSlots.push_back(static_cast<std::uint32_t>(idx));
        }
        return slot;
    };
    const auto cellFind = [&](TileKey gridPos) noexcept -> const VisibleCellSlot* {
        const std::size_t mask = cellSlots.size() - 1;
        std::size_t idx = hashGridPos(gridPos, mask);
        while (cellSlots[idx].gen == cellGen) {
            if (cellSlots[idx].gridPos == gridPos) {
                return &cellSlots[idx];
            }
            idx = (idx + 1) & mask;
        }
        return nullptr;
    };

    for (const CanvasViewState& view : gAppState.canvasViews) {
        if (view.id == kCanvasViewInvalid || view.rect.width <= 0 || view.rect.height <= 0) {
            continue;
        }
        const auto windowState = WindowGetState(view.window);
        if (!windowState) {
            continue;
        }
        const auto left = static_cast<float>(view.rect.x);
        const auto top = static_cast<float>(view.rect.y);
        const auto right = static_cast<float>(view.rect.x + view.rect.width);
        const auto bottom = static_cast<float>(view.rect.y + view.rect.height);
        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
        for (const auto [cornerX, cornerY] :
             {std::pair{left, top}, std::pair{right, top}, std::pair{left, bottom}, std::pair{right, bottom}}) {
            const ViewPoint point = ViewPointFromPointer(view.rect, windowState->dpiScale, cornerX, cornerY);
            const Viewport corner = ViewportMove(view.viewport, -point.x, -point.y);
            minX = std::min(minX, corner.posX);
            minY = std::min(minY, corner.posY);
            maxX = std::max(maxX, corner.posX);
            maxY = std::max(maxY, corner.posY);
        }
        const auto tileOf = [](double pos) {
            return static_cast<TileAxis>(std::floor(pos / kTileSize));
        };
        const TileGridPos min{.x = tileOf(minX), .y = tileOf(minY)};
        const TileGridPos max{.x = tileOf(maxX), .y = tileOf(maxY)};

        CanvasState& canvas = gAppState.canvases[view.canvas];
        const TileMip level = TileLevelForZoom(view.viewport.zoomX, gAppState.tileLodBias);
        const Layer root = canvas.layersOrder.back();
        const bool hasSelection = canvas.selection != kLayerInvalid && !SelectionEmpty(canvas.selectionBounds);

        // Precompute visibility once per layer instead of walking parent chains on every tile.
        std::bitset<kLayerMax> layerShown{};
        for (const Layer layer : canvas.layersOrder) {
            if (layer != root && LayerShown(canvas, layer)) {
                layerShown.set(layer);
            }
        }

        touchedSlots.clear();
        fallbackRootTiles.clear();
        if (++cellGen == 0) {
            for (VisibleCellSlot& slot : cellSlots) {
                slot.gen = 0;
            }
            cellGen = 1;
        }

        const std::uint32_t tileCount = static_cast<std::uint32_t>(canvas.tiles.size());
        for (std::uint32_t i = 0; i < tileCount; ++i) {
            TileState& tile = canvas.tiles[i];
            const TileGridPos gridPos = TileKeyGridPos(tile.key);
            if (gridPos.x < min.x || gridPos.x > max.x || gridPos.y < min.y || gridPos.y > max.y) {
                continue;
            }
            const TileMip mip = TileKeyMip(tile.key);
            const Layer layer = TileKeyLayer(tile.key);
            if (hasSelection && layer == canvas.selection && mip == 0) {
                tile.visibleFrame = frame;
                TileAtlasCellMarkVisible(tile.cell);
            }
            if (layer != root) {
                if (mip == 0 && !HasAnyFlag(tile.flags, TileFlags::Composite) && layerShown.test(layer)) {
                    cellGetOrInsert(TileGridPosKey(tile.key)).flags |= kVisibleHasShownChild;
                }
                continue;
            }
            VisibleCellSlot& cell = cellGetOrInsert(TileGridPosKey(tile.key));
            const bool loaded = HasAnyFlag(tile.flags, TileFlags::Loaded);
            if (loaded) {
                cell.mipMask |= static_cast<std::uint8_t>(1u << mip);
            }
            if (mip == 0) {
                cell.flags |= kVisibleHasRoot0;
                if (HasAnyFlag(tile.flags, TileFlags::Dirty)) {
                    cell.flags |= kVisibleRoot0Dirty;
                }
                if (tile.cell == kTileAtlasCellInvalid) {
                    cell.flags |= kVisibleRoot0Evicted;
                }
            }
            if (mip == level) {
                tile.visibleFrame = frame;
                TileAtlasCellMarkVisible(tile.cell);
            } else if (loaded) {
                fallbackRootTiles.push_back(i);
            }
        }

        // Resolve fallback root mips from the bitmask (zero hash-map lookups).
        const std::uint8_t levelBit = static_cast<std::uint8_t>(1u << level);
        for (const std::uint32_t tileIdx : fallbackRootTiles) {
            TileState& tile = canvas.tiles[tileIdx];
            const VisibleCellSlot* cell = cellFind(TileGridPosKey(tile.key));
            if (!cell) {
                continue;
            }
            const TileMip mip = TileKeyMip(tile.key);
            const bool levelLoaded = (cell->mipMask & levelBit) != 0;
            if ((!levelLoaded && mip == 0) || mip == DrawnLevelFromMask(cell->mipMask, level)) {
                tile.visibleFrame = frame;
                TileAtlasCellMarkVisible(tile.cell);
            }
        }

        // Only emit compositeWants for grid positions that actually need compositing (dirty, evicted without
        // the view's mip level loaded, or missing a root tile while a shown child layer has tiles there).
        for (const std::uint32_t slotIdx : touchedSlots) {
            const VisibleCellSlot& cell = cellSlots[slotIdx];
            bool needsComposite = false;
            if ((cell.flags & kVisibleHasRoot0) != 0) {
                const bool dirty = (cell.flags & kVisibleRoot0Dirty) != 0;
                const bool evicted = (cell.flags & kVisibleRoot0Evicted) != 0;
                const bool levelShown = level != 0 && (cell.mipMask & levelBit) != 0;
                needsComposite = dirty || (evicted && !levelShown);
            } else {
                needsComposite = (cell.flags & kVisibleHasShownChild) != 0;
            }
            if (needsComposite) {
                canvas.compositeWants.push_back(CompositeWant{.gridPos = cell.gridPos, .level = level});
            }
        }
    }
    // One want per grid position, at the finest level shown (only non-trivial when multiple views share a canvas).
    for (CanvasState& canvas : gAppState.canvases) {
        std::vector<CompositeWant>& wants = canvas.compositeWants;
        if (wants.size() <= 1) {
            continue;
        }
        std::ranges::sort(wants, [](const CompositeWant& a, const CompositeWant& b) {
            return a.gridPos < b.gridPos || (a.gridPos == b.gridPos && a.level < b.level);
        });
        const auto [first, last] = std::ranges::unique(wants, {}, &CompositeWant::gridPos);
        wants.erase(first, last);
    }
}

// Before the view leaves `previous`. The oldest steps go past kNavigationHistoryMax, and nothing is left to redo.
void NavigationPush(CanvasView view, const Viewport& previous) noexcept {
    CanvasViewState& state = gAppState.canvasViews[view];
    if (state.viewportUndo.size() == kNavigationHistoryMax) {
        state.viewportUndo.erase(state.viewportUndo.begin());
    }
    state.viewportUndo.push_back(previous);
    state.viewportRedo.clear();
    gAppState.viewStepView = kCanvasViewInvalid;
}

// Back to the previous viewport, or forward again with `redo`.
void NavigationStep(CanvasView view, bool redo) noexcept {
    ZoneScopedN("NavigationStep");
    CanvasViewState& state = gAppState.canvasViews[view];
    std::vector<Viewport>& from = redo ? state.viewportRedo : state.viewportUndo;
    std::vector<Viewport>& to = redo ? state.viewportUndo : state.viewportRedo;
    if (from.empty()) {
        return;
    }
    to.push_back(state.viewport);
    state.viewport = from.back();
    from.pop_back();
    gAppState.viewStepView = kCanvasViewInvalid;
}

// Before a wheel notch or zoom key changes the view: a history step of its own, unless a drag holds one already or the
// last notch or key on this view was moments ago, so a run of them is one step.
void ViewStepBegin(CanvasView view) noexcept {
    AppState& app = gAppState;
    const auto now = std::chrono::steady_clock::now();
    if (app.navigate.mode == NavigateMode::None
        && (app.viewStepView != view || now - app.viewStepTime > kViewStepMerge)) {
        NavigationPush(view, app.canvasViews[view].viewport);
    }
    app.viewStepView = view;
    app.viewStepTime = now;
}

[[nodiscard]] bool ViewportEqual(const Viewport& a, const Viewport& b) noexcept {
    return a.posX == b.posX && a.posY == b.posY && a.zoomX == b.zoomX && a.zoomY == b.zoomY && a.rot == b.rot;
}

// Starts a drag with `button`, or switches the one in progress to `mode` from where it is, keeping its button.
void NavigateBegin(CanvasView view, NavigateMode mode, Button button = Button::Left) noexcept {
    ZoneScopedN("NavigateBegin");
    const Viewport& viewport = gAppState.canvasViews[view].viewport;
    const bool dragging = gAppState.navigate.mode != NavigateMode::None;
    gAppState.navigate = NavigateState{
        .viewportStart = viewport,
        .gestureStart = dragging ? gAppState.navigate.gestureStart : viewport,
        .pointerStartX = gAppState.pointerX,
        .pointerStartY = gAppState.pointerY,
        .view = view,
        .mode = mode,
        .button = dragging ? gAppState.navigate.button : button,
    };
}

// The zoom nearest `zoom` at which texels land on whole pixels or in small ratios at some level: whole
// magnifications above 1, else 2^-k or 2/3 * 2^-k (1, 2/3, 1/2, 1/3, 1/4, 1/6...).
[[nodiscard]] float ZoomSnap(float zoom) noexcept {
    if (zoom >= 1.0f) {
        return std::round(zoom);
    }
    const float upper = std::exp2(-std::floor(-std::log2(zoom)));
    float best = upper;
    for (const float candidate : {upper * (2.0f / 3.0f), upper * 0.5f}) {
        if (std::abs(std::log(zoom / candidate)) < std::abs(std::log(zoom / best))) {
            best = candidate;
        }
    }
    return best;
}

void NavigateUpdate() noexcept {
    ZoneScopedN("NavigateUpdate");
    const NavigateState& navigate = gAppState.navigate;
    CanvasViewState& view = gAppState.canvasViews[navigate.view];
    const auto windowState = WindowGetState(view.window);
    if (!windowState) {
        return;
    }
    const auto [startX, startY] =
        ViewPointFromPointer(view.rect, windowState->dpiScale, navigate.pointerStartX, navigate.pointerStartY);
    const auto [x, y] = ViewPointFromPointer(view.rect, windowState->dpiScale, gAppState.pointerX, gAppState.pointerY);
    const Viewport start = navigate.viewportStart;

    switch (navigate.mode) {
        case NavigateMode::Pan:
            view.viewport = ViewportMove(start, x - startX, y - startY);
            break;
        case NavigateMode::Zoom: {
            // Right or up zooms in.
            float amount = std::exp2(((x - startX) - (y - startY)) / kZoomDragDips);
            if (HasAnyFlag(gAppState.keyMods, KeyMod::Alt)) {
                const float zoom = std::abs(start.zoomX);
                amount = ZoomSnap(zoom * amount) / zoom;
            }
            view.viewport = ViewportZoom(start, amount, amount, gAppState.zoomMin, gAppState.zoomMax);
            break;
        }
        case NavigateMode::Rotate: {
            // A single flip mirrors the turn on screen, so it is reversed to keep following the pointer.
            const bool mirrored = (start.zoomX < 0.0f) != (start.zoomY < 0.0f);
            const float turn = std::atan2(y, x) - std::atan2(startY, startX);
            view.viewport = ViewportRotate(start, mirrored ? -turn : turn);
            if (HasAnyFlag(gAppState.keyMods, KeyMod::Alt)) {
                view.viewport.rot = std::remainder(std::round(view.viewport.rot / kRotateSnap) * kRotateSnap,
                                                   2.0f * std::numbers::pi_v<float>);
            }
            break;
        }
        case NavigateMode::None:
            break;
    }
    view.viewport = ViewportSnap(view.viewport, windowState->dpiScale);
}

// A drag that left the view somewhere else is one history step.
void NavigateEnd() noexcept {
    const NavigateState& navigate = gAppState.navigate;
    if (navigate.mode != NavigateMode::None
        && !ViewportEqual(navigate.gestureStart, gAppState.canvasViews[navigate.view].viewport)) {
        NavigationPush(navigate.view, navigate.gestureStart);
    }
    gAppState.navigate = {};
}

// view.reset: one step on its own, or part of the drag in progress, which goes on from the reset view.
void ViewReset(Window window) noexcept {
    AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return;
    }
    const auto windowState = WindowGetState(window);
    const float dpiScale = windowState ? windowState->dpiScale : 1.0f;
    if (app.navigate.mode == NavigateMode::None) {
        NavigationPush(view, app.canvasViews[view].viewport);
    }
    const float zoom = AppZoomDefault(dpiScale);
    app.canvasViews[view].viewport =
        ViewportSnap(ViewportResetZoomRotation(app.canvasViews[view].viewport, zoom), dpiScale);
    if (app.navigate.mode != NavigateMode::None) {
        NavigateBegin(app.navigate.view, app.navigate.mode);
    }
}

// Like the reset.
void ViewFlip(Window window, bool vertical) noexcept {
    AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return;
    }
    if (app.navigate.mode == NavigateMode::None) {
        NavigationPush(view, app.canvasViews[view].viewport);
    }
    app.canvasViews[view].viewport = ViewportZoom(app.canvasViews[view].viewport, vertical ? 1.0f : -1.0f,
                                                  vertical ? -1.0f : 1.0f, kViewportZoomMin, kViewportZoomMax);
    if (app.navigate.mode != NavigateMode::None) {
        NavigateBegin(app.navigate.view, app.navigate.mode);
    }
}

// The view fits one of the places carrying every selected tag: `step` past the one holding the view's center, wrapping
// around, or the nearest one when none holds it. Flips and rotation are kept.
void TagIslandShow(Window window, int step) noexcept {
    AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    const auto windowState = WindowGetState(window);
    if (view == kCanvasViewInvalid || !windowState) {
        return;
    }
    const Viewport& viewport = app.canvasViews[view].viewport;
    const std::vector<TagIsland>& islands = app.canvases[app.canvasViews[view].canvas].tagSelectedIslands;
    const auto first = islands.begin();
    const auto last = islands.end();
    if (first == last) {
        return;
    }
    constexpr auto kSize = static_cast<double>(kTileSize);
    const double x = viewport.posX / kSize;
    const double y = viewport.posY / kSize;
    const auto holding = std::find_if(first, last, [x, y](const TagIsland& island) {
        return x >= island.minX && x < island.maxX + 1 && y >= island.minY && y < island.maxY + 1;
    });
    auto next = first;
    if (holding != last) {
        const auto count = last - first;
        next = first + ((((holding - first) + step) % count) + count) % count;
    } else {
        const auto distance = [x, y](const TagIsland& island) {
            const double dx = ((island.minX + island.maxX + 1) * 0.5) - x;
            const double dy = ((island.minY + island.maxY + 1) * 0.5) - y;
            return (dx * dx) + (dy * dy);
        };
        next = std::min_element(first, last,
                                [&](const TagIsland& a, const TagIsland& b) { return distance(a) < distance(b); });
    }
    const double width = static_cast<double>(next->maxX - next->minX + 1) * kSize;
    const double height = static_cast<double>(next->maxY - next->minY + 1) * kSize;
    // The island's box as the rotated view shows it, with a margin around.
    const double c = std::abs(std::cos(viewport.rot));
    const double s = std::abs(std::sin(viewport.rot));
    const CanvasViewRect& rect = app.canvasViews[view].rect;
    const double fit = 0.9
                     * std::min(static_cast<double>(rect.width) / ((width * c) + (height * s)),
                                static_cast<double>(rect.height) / ((width * s) + (height * c)));
    const float zoom = std::clamp(static_cast<float>(fit / windowState->dpiScale), app.zoomMin, app.zoomMax);
    Viewport fitted = viewport;
    fitted.posX = (static_cast<double>(next->minX) * kSize) + (width * 0.5);
    fitted.posY = (static_cast<double>(next->minY) * kSize) + (height * 0.5);
    fitted.zoomX = std::copysign(zoom, viewport.zoomX);
    fitted.zoomY = std::copysign(zoom, viewport.zoomY);
    if (app.navigate.mode == NavigateMode::None) {
        NavigationPush(view, viewport);
    }
    app.canvasViews[view].viewport = ViewportSnap(fitted, windowState->dpiScale);
    if (app.navigate.mode != NavigateMode::None) {
        NavigateBegin(app.navigate.view, app.navigate.mode);
    }
}

// Through the navigation history, when no drag is in progress.
void ViewStep(Window window, bool forward) noexcept {
    const CanvasView view = WindowCanvasView(window);
    if (view != kCanvasViewInvalid && gAppState.navigate.mode == NavigateMode::None) {
        NavigationStep(view, forward);
    }
}

// The next zoom past `zoom`, in or out, among those ZoomSnap lands on: 1, 1.5, 2, 3, 4, 6... and 2/3, 1/2, 1/3, 1/4...
[[nodiscard]] float ZoomLevelNext(float zoom, bool in) noexcept {
    float next = in ? kViewportZoomMax : kViewportZoomMin;
    for (int k = -7; k <= 6; ++k) {
        const float power = std::exp2(static_cast<float>(k));
        for (const float level : {power, power * (k < 0 ? 4.0f / 3.0f : 1.5f)}) {
            if (in && level > zoom * 1.01f) {
                next = std::min(next, level);
            } else if (!in && level < zoom / 1.01f) {
                next = std::max(next, level);
            }
        }
    }
    return next;
}

// view.zoomIn, view.zoomOut and view.zoomActual, around the view center; flips and rotation are kept.
void ViewZoom(Window window, ActionId action) noexcept {
    AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    const auto windowState = WindowGetState(window);
    if (view == kCanvasViewInvalid || !windowState) {
        return;
    }
    Viewport& viewport = app.canvasViews[view].viewport;
    const float zoomX = std::abs(viewport.zoomX);
    const float zoomY = std::abs(viewport.zoomY);
    float amountX = 1.0f / zoomX;
    float amountY = 1.0f / zoomY;
    if (action != ActionId::ViewZoomActual) {
        amountX = ZoomLevelNext(zoomX, action == ActionId::ViewZoomIn) / zoomX;
        amountY = amountX;
    }
    ViewStepBegin(view);
    viewport = ViewportSnap(ViewportZoom(viewport, amountX, amountY, app.zoomMin, app.zoomMax), windowState->dpiScale);
    if (app.navigate.mode != NavigateMode::None) {
        NavigateBegin(app.navigate.view, app.navigate.mode);
    }
}

// A wheel notch over a view zooms around the pointer, keeping the canvas point under it; during a right drag it turns
// the view 15 degrees around the pointer instead, and the pan goes on from there. Up zooms in and turns clockwise.
[[nodiscard]] bool NavigateWheel(const WheelEvent& wheel, bool uiWants) noexcept {
    AppState& app = gAppState;
    const bool turning = app.navigate.mode == NavigateMode::Pan && app.navigate.button == Button::Right;
    const bool busy = (app.stroke.canvas != kCanvasInvalid && !app.stroke.ended && !AppTransforming()
                       && !AppColorAdjusting())
                   || app.transform.drag != TransformDrag::None || app.eyedropper.view != kCanvasViewInvalid
                   || app.tagDrag.view != kCanvasViewInvalid || app.exportZoneDrag.mode != ExportZoneDragMode::None
                   || app.rulerDrag.mode != RulerDragMode::None
                   || app.navigate.mode != NavigateMode::None;
    if (wheel.window >= kWindowMax || wheel.deltaY == 0.0f || (!turning && (uiWants || busy))) {
        return turning;
    }
    const CanvasView view = turning ? app.navigate.view : WindowViewUnderPointer(wheel.window);
    const auto windowState = WindowGetState(wheel.window);
    if (view == kCanvasViewInvalid || !windowState || app.canvasViews[view].window != wheel.window) {
        return turning;
    }
    CanvasViewState& state = app.canvasViews[view];
    const auto [x, y] = ViewPointFromPointer(state.rect, windowState->dpiScale, app.pointerX, app.pointerY);
    Viewport viewport = ViewportMove(state.viewport, -x, -y);
    if (turning) {
        // A single flip mirrors the turn on screen.
        const bool mirrored = (viewport.zoomX < 0.0f) != (viewport.zoomY < 0.0f);
        const float turn = wheel.deltaY * kRotateSnap;
        viewport = ViewportRotate(viewport, mirrored ? -turn : turn);
    } else {
        const float amount = std::exp2(wheel.deltaY / kWheelZoomNotches);
        viewport = ViewportZoom(viewport, amount, amount, app.zoomMin, app.zoomMax);
        ViewStepBegin(view);
    }
    state.viewport = ViewportSnap(ViewportMove(viewport, x, y), windowState->dpiScale);
    if (turning) {
        NavigateBegin(view, NavigateMode::Pan);
    }
    return true;
}

// While view.navigate is held: left drag pans, with Ctrl zooms and with Shift rotates, around the view center. Holding
// Alt snaps the zoom (ZoomSnap) and the rotation to 15 degrees. Pressing or releasing Ctrl or Shift mid-drag switches
// mode from where the pointer is. Without the keyboard: right drag pans, and the wheel zooms or, during that drag,
// rotates (NavigateWheel). Returns true when the event belongs to navigation. Releases and focus loss are handled even
// when the UI wants them, so a drag never sticks.
[[nodiscard]] bool Navigate(const Event& event, bool uiWants) noexcept {
    ZoneScopedN("Navigate");
    AppState& app = gAppState;
    switch (event.type) {
        case EventType::Key: {
            const NavigateMode mode = NavigateModeFromMods(app.keyMods);
            if (app.navigate.mode == NavigateMode::None || app.navigate.button != Button::Left) {
                return false;
            }
            if (app.navigate.mode != mode) {
                NavigateBegin(app.navigate.view, mode);
            } else {
                // Alt pressed or released snaps or frees the view right away.
                NavigateUpdate();
            }
            return false;
        }
        case EventType::Button: {
            const Button button = event.button.button;
            if (button != Button::Left && button != Button::Right) {
                return false;
            }
            if (event.button.inputState == InputState::Release && app.navigate.mode != NavigateMode::None
                && app.navigate.button == button) {
                NavigateEnd();
                return true;
            }
            const CanvasView view = WindowCanvasView(event.button.window);
            if (view == kCanvasViewInvalid || event.button.inputState != InputState::Press || uiWants
                || app.navigate.mode != NavigateMode::None) {
                return false;
            }
            if (button == Button::Left && app.spaceDown) {
                NavigateBegin(view, NavigateModeFromMods(app.keyMods));
                return true;
            }
            // Not over a stroke or a drag of another kind; a transform waiting for its next drag lets it pan.
            if (button == Button::Right && !app.spaceDown
                && (app.stroke.canvas == kCanvasInvalid || app.stroke.ended || AppTransforming()
                    || AppColorAdjusting())
                && app.transform.drag == TransformDrag::None && app.eyedropper.view == kCanvasViewInvalid
                && app.tagDrag.view == kCanvasViewInvalid
                && app.exportZoneDrag.mode == ExportZoneDragMode::None
                && app.rulerDrag.mode == RulerDragMode::None) {
                NavigateBegin(view, NavigateMode::Pan, Button::Right);
                return true;
            }
            return false;
        }
        case EventType::Wheel:
            return NavigateWheel(event.wheel, uiWants);
        case EventType::Pointer: {
            if (app.navigate.mode == NavigateMode::None
                || app.canvasViews[app.navigate.view].window != event.pointer.window) {
                return false;
            }
            NavigateUpdate();
            return true;
        }
        case EventType::WindowFocus:
            if (!event.windowFocus.focused) {
                NavigateEnd();
            }
            return false;
        default:
            return false;
    }
}

#if defined(MIDORI_DEBUG)
// How often the files of the shaders in use and their textures are looked at for changes. Other builds read them again
// from the Tool window.
constexpr std::chrono::milliseconds kBrushCheckInterval{500};
#endif

// A param or curve keeps its value while the new brush has one of the same name and type; the others start from its
// defaults.
void BrushParamsRemap(BrushState& brush, const MdslBrush& from, const MdslBrush& to) noexcept {
    const BrushState before = brush;
    BrushParamsDefault(brush, to);
    for (std::size_t i = 0; i < to.params.size(); ++i) {
        const int j = BrushParamFind(from.params, to.params[i].name);
        if (j >= 0 && from.params[static_cast<std::size_t>(j)].type == to.params[i].type) {
            brush.params[i] = before.params[static_cast<std::size_t>(j)];
        }
    }
    for (std::size_t i = 0; i < to.curves.size(); ++i) {
        if (const int j = BrushCurveFind(from.curves, to.curves[i].name); j >= 0) {
            brush.curves[i] = before.curves[static_cast<std::size_t>(j)];
        }
    }
}

// Reads the image at `path` into the shader's texture `slot`; none when it cannot be read.
void BrushTextureLoad(std::uint32_t shader, std::uint32_t slot, std::filesystem::path path, bool chosen) noexcept {
    BrushTextureState& texture = gAppState.tools.shaders[shader].textures[slot];
    texture = BrushTextureState{.path = std::move(path), .writeTime = {}, .error = {}, .chosen = chosen};
    Result<PlatformImage> image = std::unexpected(Error::ImageDecodeFailed);
    if (!texture.path.empty()) {
        std::error_code ec;
        texture.writeTime = std::filesystem::last_write_time(texture.path, ec);
        image = PlatformImageRead(texture.path);
        if (!image) {
            texture.error = std::format("{}: {}", PathUtf8(texture.path.filename()), ErrorMessage(image.error()));
        }
    }
    if (const auto set = GraphicsBrushTextureSet(shader, slot, image ? &*image : nullptr); !set) {
        texture.error = std::format("{}: {}", PathUtf8(texture.path.filename()), ErrorMessage(set.error()));
    }
}

// A stroke going on paints with it: its dabs hold the params of the brush it began with.
bool BrushShaderStroking(std::uint32_t shader) noexcept {
    const StrokeState& stroke = gAppState.stroke;
    return stroke.canvas != kCanvasInvalid && stroke.shader == shader;
}

// Takes the shader's compiled `pending`, which its tools follow, so only while no stroke uses it. A texture keeps the
// image picked for it while the new brush has one of the same name; the others read the one its source names next to
// its file.
void BrushShaderReplace(std::uint32_t index) noexcept {
    ToolsState& tools = gAppState.tools;
    ToolShader& shader = tools.shaders[index];
    MdslBrush brush = std::move(shader.pending);
    shader.pending = {};
    for (ToolState& tool : tools.library) {
        if (tool.shader == index) {
            BrushParamsRemap(tool.brush, shader.brush, brush);
        }
    }
    const std::filesystem::path folder = shader.path.parent_path();
    const auto before = shader.textures;
    for (std::uint32_t i = 0; i < kMdslTexturesMax; ++i) {
        std::filesystem::path path;
        bool chosen = false;
        if (i < brush.textures.size()) {
            const auto old = std::ranges::find(shader.brush.textures, brush.textures[i].name, &MdslTexture::name);
            const auto j = static_cast<std::size_t>(old - shader.brush.textures.begin());
            if (old != shader.brush.textures.end() && before[j].chosen) {
                path = before[j].path;
                chosen = true;
            } else if (!brush.textures[i].path.empty() && !folder.empty()) {
                path = folder
                     / std::filesystem::path(
                           std::u8string(brush.textures[i].path.begin(), brush.textures[i].path.end()));
            }
        }
        if (path != before[i].path || !before[i].error.empty()) {
            BrushTextureLoad(index, i, path, chosen);
        }
        shader.textures[i].chosen = chosen;
    }
    shader.brush = std::move(brush);
}

// Its pipeline compiles on another thread; BrushShadersUpdate takes it once ready.
void BrushShaderCompile(std::uint32_t index, MdslBrush brush) noexcept {
    ToolShader& shader = gAppState.tools.shaders[index];
    shader.pending = std::move(brush);
    shader.compiling = true;
    shader.ready = false;
    GraphicsBrushCompile(index, shader.pending.hlsl);
}

// The built-in shader as Midori was built with it, another read again from its file: translated on the main thread,
// which is quick.
void BrushShaderLoad(std::uint32_t index) noexcept {
    ToolShader& shader = gAppState.tools.shaders[index];
    if (shader.path.empty()) {
        auto brush = MdslTranslate(round_mdsl);
        MIDORI_ASSERT_ALWAYS(brush.has_value(), "round.mdsl: {}", brush ? "" : brush.error().message);
        BrushShaderCompile(index, std::move(*brush));
        return;
    }
    std::error_code ec;
    shader.writeTime = std::filesystem::last_write_time(shader.path, ec);
    if (auto brush = ToolShaderRead(shader.path, shader.error)) {
        BrushShaderCompile(index, std::move(*brush));
    }
}

// Its file and textures read again, once no stroke uses it.
void BrushShaderReload(std::uint32_t index) noexcept {
    if (BrushShaderStroking(index)) {
        return;
    }
    BrushShaderLoad(index);
    const ToolShader& shader = gAppState.tools.shaders[index];
    for (std::uint32_t i = 0; i < kMdslTexturesMax; ++i) {
        if (!shader.textures[i].path.empty()) {
            BrushTextureLoad(index, i, shader.textures[i].path, shader.textures[i].chosen);
        }
    }
}

// The current tool's shader compiles the first time it is picked. In debug builds a shader in use reads its file and
// textures again when they change. A compiled pipeline is taken once no stroke uses its shader.
void BrushShadersUpdate() noexcept {
    AppState& app = gAppState;
    std::vector<ToolShader>& shaders = app.tools.shaders;
    if (const ToolState& tool = ToolCurrent(app.tools);
        tool.target == ToolTarget::Layer && !GraphicsBrushLoaded(tool.shader) && !shaders[tool.shader].compiling
        && !shaders[tool.shader].ready && shaders[tool.shader].error.empty()) {
        BrushShaderLoad(tool.shader);
    }
#if defined(MIDORI_DEBUG)
    if (const auto now = std::chrono::steady_clock::now(); now - app.brushCheckTime >= kBrushCheckInterval) {
        app.brushCheckTime = now;
        for (std::uint32_t i = 0; i < shaders.size(); ++i) {
            const ToolShader& shader = shaders[i];
            if (shader.path.empty() || BrushShaderStroking(i) || (!GraphicsBrushLoaded(i) && shader.error.empty())) {
                continue;
            }
            std::error_code ec;
            if (const auto time = std::filesystem::last_write_time(shader.path, ec); !ec && time != shader.writeTime) {
                BrushShaderLoad(i);
            }
            for (std::uint32_t t = 0; t < kMdslTexturesMax; ++t) {
                const BrushTextureState& texture = shader.textures[t];
                if (!texture.path.empty() && std::filesystem::last_write_time(texture.path, ec) != texture.writeTime
                    && !ec) {
                    BrushTextureLoad(i, t, texture.path, texture.chosen);
                }
            }
        }
    }
#endif
    std::uint32_t index = 0;
    std::string log;
    switch (GraphicsBrushPoll(index, log)) {
        case GraphicsBrushStatus::Ready:
            shaders[index].ready = shaders[index].compiling;
            shaders[index].compiling = false;
            break;
        case GraphicsBrushStatus::Failed:
            if (shaders[index].compiling) {
                shaders[index].error = std::move(log);
            }
            shaders[index].compiling = false;
            break;
        case GraphicsBrushStatus::None:
        case GraphicsBrushStatus::Compiling:
            break;
    }
    for (std::uint32_t i = 0; i < shaders.size(); ++i) {
        if (shaders[i].ready && !BrushShaderStroking(i)) {
            GraphicsBrushUse(i);
            BrushShaderReplace(i);
            shaders[i].ready = false;
        }
    }
}

// The current tool paints with the shader at `path`, the built-in one when empty; its params keep their values by name.
// Its own shader is read again.
void BrushShaderSet(const std::filesystem::path& path) noexcept {
    ToolsState& tools = gAppState.tools;
    const std::uint32_t index = ToolShaderAdd(tools, path);
    if (index >= kToolShadersMax) {
        MIDORI_LOG_WARN("{} brush files are open already, {} is not opened", kToolShadersMax, PathUtf8(path));
        return;
    }
    ToolState& tool = ToolCurrent(tools);
    if (index == tool.shader) {
        BrushShaderReload(index);
        return;
    }
    BrushParamsRemap(tool.brush, tools.shaders[tool.shader].brush, tools.shaders[index].brush);
    tool.shader = index;
}

[[nodiscard]] Result<void> AppBrushOpen(Window window) noexcept {
    ZoneScopedN("AppBrushOpen");
    const DialogFileInfo info{
        .initial = {},
        .typeName = TextGet(Text::BrushFileType),
        .extension = "mdsl",
        .window = window,
    };
    gAppState.modal = true;
    auto path = DialogFileOpen(info);
    gAppState.modal = false;
    if (!path) {
        AppError(window, TextGet(Text::ErrorFileDialog), path.error());
        return std::unexpected(path.error());
    }
    if (!path->empty()) {
        BrushShaderSet(*path);
    }
    return {};
}

// A picked image stays the texture's until the brush has no texture of that name.
[[nodiscard]] Result<void> AppBrushTextureOpen(Window window, std::uint32_t slot) noexcept {
    ZoneScopedN("AppBrushTextureOpen");
    const std::uint32_t shader = ToolCurrent(gAppState.tools).shader;
    const DialogFileInfo info{
        .initial = gAppState.tools.shaders[shader].textures[slot].path,
        .typeName = TextGet(Text::BrushImageFileType),
        .extension = "png;jpg;jpeg;bmp;tif;tiff;webp",
        .window = window,
    };
    gAppState.modal = true;
    auto path = DialogFileOpen(info);
    gAppState.modal = false;
    if (!path) {
        AppError(window, TextGet(Text::ErrorFileDialog), path.error());
        return std::unexpected(path.error());
    }
    if (!path->empty()) {
        BrushTextureLoad(shader, slot, *path, true);
    }
    return {};
}

// BrushAdjustBegin only starts for a brush that has the param.
[[nodiscard]] float& BrushAdjustTarget(BrushState& brush, BrushAdjustMode mode) noexcept {
    const int param = BrushAdjustParam(ToolSource(gAppState.tools, ToolCurrent(gAppState.tools)).params, mode);
    return brush.params[static_cast<std::size_t>(std::max(param, 0))].value[0];
}

[[nodiscard]] float BrushAdjustValue(const BrushAdjustState& adjust) noexcept {
    if (adjust.mode == BrushAdjustMode::LayerOpacity) {
        return gAppState.canvases[gAppState.canvasViews[adjust.view].canvas].layers[adjust.layer].opacity;
    }
    return BrushAdjustTarget(ToolCurrent(gAppState.tools).brush, adjust.mode);
}

void BrushAdjustValueSet(const BrushAdjustState& adjust, float value) noexcept {
    if (adjust.mode != BrushAdjustMode::LayerOpacity) {
        BrushAdjustTarget(ToolCurrent(gAppState.tools).brush, adjust.mode) = value;
        return;
    }
    const Canvas canvas = gAppState.canvasViews[adjust.view].canvas;
    const bool wasModified = gAppState.canvases[canvas].modified;
    LayerProperties properties = LayerPropertiesGet(gAppState.canvases[canvas], adjust.layer);
    properties.opacity = value;
    if (LayerPropertiesSet(canvas, adjust.layer, properties)) {
        CanvasEdited(canvas, wasModified);
    }
}

// A layer opacity kept is one undo step from where it started.
void BrushAdjustKeep() noexcept {
    BrushAdjustState& adjust = gAppState.brushAdjust;
    if (adjust.mode == BrushAdjustMode::LayerOpacity) {
        const Canvas canvas = gAppState.canvasViews[adjust.view].canvas;
        LayerProperties before = LayerPropertiesGet(gAppState.canvases[canvas], adjust.layer);
        before.opacity = adjust.startValue;
        LayerPropertiesCommit(canvas, std::span(&adjust.layer, 1), std::span(&before, 1));
    }
    adjust = {};
}

[[nodiscard]] float BrushAdjustPixelsPerUnit(const BrushAdjustState& adjust, float dpiScale) noexcept {
    if (adjust.mode == BrushAdjustMode::Radius) {
        return std::abs(gAppState.canvasViews[adjust.view].viewport.zoomX) * dpiScale;
    }
    return kBrushAdjustRangeDips * dpiScale;
}

// Alt snaps to a power of two, as it snaps navigation; a layer opacity to a multiple of 5%.
void BrushAdjustApply() noexcept {
    ZoneScopedN("BrushAdjustApply");
    const BrushAdjustState& adjust = gAppState.brushAdjust;
    float value = adjust.value;
    if (HasAnyFlag(gAppState.keyMods, KeyMod::Alt) && adjust.mode == BrushAdjustMode::LayerOpacity) {
        value = std::round(value * 20.0f) / 20.0f;
    } else if (HasAnyFlag(gAppState.keyMods, KeyMod::Alt) && value > 0.0f) {
        value = std::exp2(std::round(std::log2(value)));
    }
    if (adjust.mode == BrushAdjustMode::LayerOpacity) {
        value = std::clamp(value, 0.0f, 1.0f);
    } else {
        const std::vector<MdslParam>& params = ToolSource(gAppState.tools, ToolCurrent(gAppState.tools)).params;
        const MdslParam& param = params[static_cast<std::size_t>(BrushAdjustParam(params, adjust.mode))];
        value = std::clamp(value, param.min, param.max);
    }
    // Whole canvas units from 1 up; only a sub-unit brush keeps a fraction. `adjust.value` keeps the fraction, so Shift
    // still moves it smoothly toward the next whole unit.
    if (adjust.mode == BrushAdjustMode::Radius && value >= 1.0f) {
        value = std::round(value);
    }
    BrushAdjustValueSet(adjust, value);
}

void BrushAdjustCancel() noexcept {
    ZoneScopedN("BrushAdjustCancel");
    BrushAdjustState& adjust = gAppState.brushAdjust;
    BrushAdjustValueSet(adjust, adjust.startValue);
    adjust = {};
}

// brush.radius, brush.opacity and brush.hardness set the current tool's brush params named size, opacity and hardness,
// layer.opacity the active layer's
// opacity, from the pointer's distance to a center placed so the current value starts under the pointer. Not while
// navigating or stroking.
void BrushAdjustBegin(Window window, BrushAdjustMode mode) noexcept {
    ZoneScopedN("BrushAdjustBegin");
    AppState& app = gAppState;
    if (app.brushAdjust.mode != BrushAdjustMode::None || app.spaceDown || app.navigate.mode != NavigateMode::None
        || (app.stroke.canvas != kCanvasInvalid && !app.stroke.ended)) {
        return;
    }
    const CanvasView view = WindowCanvasView(window);
    const auto windowState = WindowGetState(window);
    if (view == kCanvasViewInvalid || !windowState) {
        return;
    }
    const CanvasState& canvas = app.canvases[app.canvasViews[view].canvas];
    if (mode == BrushAdjustMode::LayerOpacity
        && (canvas.activeLayer == kLayerInvalid || canvas.merge.result != kLayerInvalid)) {
        return;
    }
    if (mode != BrushAdjustMode::LayerOpacity
        && BrushAdjustParam(ToolSource(app.tools, ToolCurrent(app.tools)).params, mode) < 0) {
        return;
    }
    BrushAdjustState& adjust = app.brushAdjust;
    adjust = BrushAdjustState{.layer = canvas.activeLayer, .view = view, .mode = mode};
    adjust.startValue = BrushAdjustValue(adjust);
    adjust.value = adjust.startValue;
    adjust.distance = adjust.value * BrushAdjustPixelsPerUnit(adjust, windowState->dpiScale);
    adjust.centerX = app.pointerX - adjust.distance;
    adjust.centerY = app.pointerY;
}

// brush.smaller and brush.larger: kBrushSizeStep at a time, in whole canvas units from 1 up, as the radius adjust keeps
// them, moving at least one. Not while stroking or adjusting.
void BrushSizeStep(bool larger) noexcept {
    AppState& app = gAppState;
    const std::vector<MdslParam>& params = ToolSource(app.tools, ToolCurrent(app.tools)).params;
    const int param = BrushAdjustParam(params, BrushAdjustMode::Radius);
    if (param < 0 || app.brushAdjust.mode != BrushAdjustMode::None
        || (app.stroke.canvas != kCanvasInvalid && !app.stroke.ended)) {
        return;
    }
    const MdslParam& info = params[static_cast<std::size_t>(param)];
    float& size = ToolCurrent(app.tools).brush.params[static_cast<std::size_t>(param)].value[0];
    float next = larger ? size * kBrushSizeStep : size / kBrushSizeStep;
    if (next >= 1.0f) {
        next = larger ? std::max(std::round(next), std::floor(size) + 1.0f)
                      : std::min(std::round(next), std::ceil(size) - 1.0f);
    }
    size = std::clamp(next, info.min, info.max);
}

// brush.opacitySet, `percent` of full opacity within the param's range. Not while stroking or adjusting.
void BrushOpacitySet(std::uint32_t percent) noexcept {
    AppState& app = gAppState;
    const std::vector<MdslParam>& params = ToolSource(app.tools, ToolCurrent(app.tools)).params;
    const int param = BrushAdjustParam(params, BrushAdjustMode::Opacity);
    if (param < 0 || app.brushAdjust.mode != BrushAdjustMode::None
        || (app.stroke.canvas != kCanvasInvalid && !app.stroke.ended)) {
        return;
    }
    const MdslParam& info = params[static_cast<std::size_t>(param)];
    ToolCurrent(app.tools).brush.params[static_cast<std::size_t>(param)].value[0] =
        std::clamp(static_cast<float>(percent) / 100.0f, info.min, info.max);
}

// Holding Shift moves the value 10 times slower and Alt snaps it to powers of two, a layer opacity to multiples of 5%,
// together or not. Left click or Enter keeps the value, right click or Escape restores it. While adjusting, every
// input event belongs to it.
[[nodiscard]] bool BrushAdjust(const Event& event) noexcept {
    ZoneScopedN("BrushAdjust");
    AppState& app = gAppState;
    BrushAdjustState& adjust = app.brushAdjust;
    if (adjust.mode == BrushAdjustMode::None) {
        return false;
    }

    switch (event.type) {
        case EventType::Key:
            if (event.key.inputState == InputState::Press
                && (event.key.key == Key::Enter || event.key.key == Key::NumPadEnter)) {
                BrushAdjustKeep();
            } else if (event.key.inputState == InputState::Press && event.key.key == Key::Escape) {
                BrushAdjustCancel();
            } else {
                BrushAdjustApply();
            }
            return true;
        case EventType::Button:
            if (event.button.inputState == InputState::Press && event.button.button == Button::Left) {
                BrushAdjustKeep();
            } else if (event.button.inputState == InputState::Press && event.button.button == Button::Right) {
                BrushAdjustCancel();
            }
            return true;
        case EventType::Pointer: {
            const Window window = app.canvasViews[adjust.view].window;
            const auto windowState = WindowGetState(window);
            if (event.pointer.window != window || !windowState) {
                return true;
            }
            const float distance = std::hypot(event.pointer.posX - adjust.centerX, event.pointer.posY - adjust.centerY);
            const float speed = HasAnyFlag(app.keyMods, KeyMod::Shift) ? 0.1f : 1.0f;
            adjust.value +=
                (distance - adjust.distance) * speed / BrushAdjustPixelsPerUnit(adjust, windowState->dpiScale);
            adjust.distance = distance;
            BrushAdjustApply();
            return true;
        }
        case EventType::Text:
        case EventType::Wheel:
            return true;
        case EventType::WindowFocus:
            if (!event.windowFocus.focused) {
                BrushAdjustCancel();
            }
            return false;
        default:
            return false;
    }
}

// Around a transform's handles, in DIPs.
constexpr float kTransformHandleReachDips = 8.0f;
constexpr double kTransformRotationSnap = std::numbers::pi / 12.0;
constexpr double kTransformScaleSnap = 0.5;
// Keeps a scale from flattening the box, which could not be turned back.
constexpr double kTransformScaleMin = 1e-3;
// Over the lifted box, the smallest divisor of a distortion against the largest: what one texel may grow to.
constexpr double kTransformDivisorRatioMin = 1.0 / 64.0;

struct CanvasPoint {
    double x;
    double y;
};

// The grid positions a transform of what is under `bounds` lifts its tiles from.
[[nodiscard]] std::size_t TransformTileCount(const SelectionBounds& bounds) noexcept {
    const auto tileOf = [](double pos) {
        return static_cast<std::int64_t>(std::floor(pos / kTileSize));
    };
    return static_cast<std::size_t>((tileOf(bounds.maxX + 1.0) - tileOf(bounds.minX - 1.0) + 1)
                                    * (tileOf(bounds.maxY + 1.0) - tileOf(bounds.minY - 1.0) + 1));
}

// `a` after `b`.
[[nodiscard]] StrokeTransform TransformCompose(const StrokeTransform& a, const StrokeTransform& b) noexcept {
    return StrokeTransform{
        .xx = (a.xx * b.xx) + (a.xy * b.yx) + (a.x * b.wx),
        .xy = (a.xx * b.xy) + (a.xy * b.yy) + (a.x * b.wy),
        .yx = (a.yx * b.xx) + (a.yy * b.yx) + (a.y * b.wx),
        .yy = (a.yx * b.xy) + (a.yy * b.yy) + (a.y * b.wy),
        .x = (a.xx * b.x) + (a.xy * b.y) + (a.x * b.w),
        .y = (a.yx * b.x) + (a.yy * b.y) + (a.y * b.w),
        .wx = (a.wx * b.xx) + (a.wy * b.yx) + (a.w * b.wx),
        .wy = (a.wx * b.xy) + (a.wy * b.yy) + (a.w * b.wy),
        .w = (a.wx * b.x) + (a.wy * b.y) + (a.w * b.w),
    };
}

// The adjugate over the determinant: a point the transform reaches maps back with a divisor above 0.
[[nodiscard]] StrokeTransform TransformInverse(const StrokeTransform& t) noexcept {
    StrokeTransform inverse{
        .xx = (t.yy * t.w) - (t.y * t.wy),
        .xy = (t.x * t.wy) - (t.xy * t.w),
        .yx = (t.y * t.wx) - (t.yx * t.w),
        .yy = (t.xx * t.w) - (t.x * t.wx),
        .x = (t.xy * t.y) - (t.x * t.yy),
        .y = (t.x * t.yx) - (t.xx * t.y),
        .wx = (t.yx * t.wy) - (t.yy * t.wx),
        .wy = (t.xy * t.wx) - (t.xx * t.wy),
        .w = (t.xx * t.yy) - (t.xy * t.yx),
    };
    const double det = (t.xx * inverse.xx) + (t.xy * inverse.yx) + (t.x * inverse.wx);
    for (double* value : {&inverse.xx, &inverse.xy, &inverse.yx, &inverse.yy, &inverse.x, &inverse.y, &inverse.wx,
                          &inverse.wy, &inverse.w}) {
        *value /= det;
    }
    return inverse;
}

// The source box onto the quad of `to`, clockwise from the top left corner (Heckbert's square to quad).
[[nodiscard]] StrokeTransform TransformQuad(const SelectionBounds& source,
                                            const std::array<CanvasPoint, 4>& to) noexcept {
    const auto [x0, y0] = to[0];
    const auto [x1, y1] = to[1];
    const auto [x2, y2] = to[2];
    const auto [x3, y3] = to[3];
    const double dx1 = x1 - x2;
    const double dy1 = y1 - y2;
    const double dx2 = x3 - x2;
    const double dy2 = y3 - y2;
    const double dx3 = x0 - x1 + x2 - x3;
    const double dy3 = y0 - y1 + y2 - y3;
    const double det = (dx1 * dy2) - (dx2 * dy1);
    const double g = ((dx3 * dy2) - (dx2 * dy3)) / det;
    const double h = ((dx1 * dy3) - (dx3 * dy1)) / det;
    const StrokeTransform square{
        .xx = x1 - x0 + (g * x1),
        .xy = x3 - x0 + (h * x3),
        .yx = y1 - y0 + (g * y1),
        .yy = y3 - y0 + (h * y3),
        .x = x0,
        .y = y0,
        .wx = g,
        .wy = h,
        .w = 1.0,
    };
    const double width = source.maxX - source.minX;
    const double height = source.maxY - source.minY;
    return TransformCompose(square, StrokeTransform{
                                        .xx = 1.0 / width,
                                        .yy = 1.0 / height,
                                        .x = -source.minX / width,
                                        .y = -source.minY / height,
                                    });
}

// The divisor stays above 0 over the box a texel around, and no texel grows past kTransformDivisorRatioMin: a quad
// folded or reaching the horizon could not be lifted.
[[nodiscard]] bool TransformLiftable(const StrokeTransform& transform, const SelectionBounds& source) noexcept {
    double min = std::numeric_limits<double>::max();
    double max = 0.0;
    for (const double x : {source.minX - 1.0, source.maxX + 1.0}) {
        for (const double y : {source.minY - 1.0, source.maxY + 1.0}) {
            const double w = (transform.wx * x) + (transform.wy * y) + transform.w;
            if (!std::isfinite(w) || w <= 0.0) {
                return false;
            }
            min = std::min(min, w);
            max = std::max(max, w);
        }
    }
    return min >= max * kTransformDivisorRatioMin;
}

[[nodiscard]] StrokeTransform TransformMatrix(const TransformParams& params, const SelectionBounds& source) noexcept {
    const double centerX = (source.minX + source.maxX) * 0.5;
    const double centerY = (source.minY + source.maxY) * 0.5;
    const double c = std::cos(params.rotation);
    const double s = std::sin(params.rotation);
    // R(rotation) S(scale).
    StrokeTransform transform{
        .xx = c * params.scaleX,
        .xy = -s * params.scaleY,
        .yx = s * params.scaleX,
        .yy = c * params.scaleY,
    };
    transform.x = centerX + params.offsetX - ((transform.xx * centerX) + (transform.xy * centerY));
    transform.y = centerY + params.offsetY - ((transform.yx * centerX) + (transform.yy * centerY));
    return params.distort == StrokeTransform{} ? transform : TransformCompose(transform, params.distort);
}

[[nodiscard]] bool TransformPlaneQuad(const TransformParams& params, const SelectionBounds& planeBounds,
                                      const PerspectivePlaneFrame& frame, StrokeTransform& out) noexcept {
    if (!frame.valid) {
        out = TransformMatrix(params, planeBounds);
        return TransformLiftable(out, planeBounds);
    }
    const double centerP = (planeBounds.minX + planeBounds.maxX) * 0.5;
    const double centerQ = (planeBounds.minY + planeBounds.maxY) * 0.5;
    const double halfW = (planeBounds.maxX - planeBounds.minX) * 0.5;
    const double halfH = (planeBounds.maxY - planeBounds.minY) * 0.5;
    const double c = std::cos(params.rotation);
    const double s = std::sin(params.rotation);
    constexpr std::array<std::array<double, 2>, 4> kCornerSigns = {{{-1.0, -1.0}, {1.0, -1.0}, {1.0, 1.0}, {-1.0, 1.0}}};
    std::array<CanvasPoint, 4> corners{};
    for (std::size_t i = 0; i < 4; ++i) {
        const double lx = kCornerSigns[i][0] * halfW * params.scaleX;
        const double ly = kCornerSigns[i][1] * halfH * params.scaleY;
        // True rigid 2D rotation inside the orthonormal 3D plane (rotation around the plane's 3D normal).
        const double p = centerP + params.offsetX + (c * lx) - (s * ly);
        const double q = centerQ + params.offsetY + (s * lx) + (c * ly);
        if (!PerspectivePlaneProject(frame, p, q, corners[i].x, corners[i].y)) {
            return false;
        }
    }
    StrokeTransform quad = TransformQuad(planeBounds, corners);
    if (params.distort != StrokeTransform{}) {
        quad = TransformCompose(quad, params.distort);
    }
    if (!TransformLiftable(quad, planeBounds)) {
        return false;
    }
    out = quad;
    return true;
}

[[nodiscard]] bool TransformPlaneCageWarp(const TransformParams& params, const SelectionBounds& planeBounds,
                                          const PerspectivePlaneFrame& frame, StrokeBezierWarp& out) noexcept {
    if (!frame.valid) {
        return false;
    }
    const double centerP = (planeBounds.minX + planeBounds.maxX) * 0.5;
    const double centerQ = (planeBounds.minY + planeBounds.maxY) * 0.5;
    const double halfW = (planeBounds.maxX - planeBounds.minX) * 0.5;
    const double halfH = (planeBounds.maxY - planeBounds.minY) * 0.5;
    const double c = std::cos(params.rotation);
    const double s = std::sin(params.rotation);
    std::array<StrokeTransformPoint, 16> samples{};
    for (std::size_t r = 0; r < 4; ++r) {
        const double sy = ((static_cast<double>(r) / 3.0) * 2.0) - 1.0;
        const double ly = sy * halfH * params.scaleY;
        for (std::size_t col = 0; col < 4; ++col) {
            const double sx = ((static_cast<double>(col) / 3.0) * 2.0) - 1.0;
            const double lx = sx * halfW * params.scaleX;
            const double p = centerP + params.offsetX + (c * lx) - (s * ly);
            const double q = centerQ + params.offsetY + (s * lx) + (c * ly);
            double ox = 0.0;
            double oy = 0.0;
            if (!PerspectivePlaneProject(frame, p, q, ox, oy)) {
                return false;
            }
            samples[(r * 4) + col] = StrokeTransformPoint{.x = ox, .y = oy};
        }
    }
    out = StrokeBezierWarpFromSamples(samples);
    return true;
}

[[nodiscard]] bool TransformPlanePixelWarp(const TransformParams& params, const SelectionBounds& planeBounds,
                                           const std::array<StrokeTransformPoint, 16>& sourcePQ,
                                           const PerspectivePlaneFrame& frame, StrokeBezierWarp& out) noexcept {
    if (!frame.valid) {
        return false;
    }
    const double centerP = (planeBounds.minX + planeBounds.maxX) * 0.5;
    const double centerQ = (planeBounds.minY + planeBounds.maxY) * 0.5;
    const double c = std::cos(params.rotation);
    const double s = std::sin(params.rotation);
    std::array<StrokeTransformPoint, 16> samples{};
    for (std::size_t i = 0; i < 16; ++i) {
        const double lx = (sourcePQ[i].x - centerP) * params.scaleX;
        const double ly = (sourcePQ[i].y - centerQ) * params.scaleY;
        const double p = centerP + params.offsetX + (c * lx) - (s * ly);
        const double q = centerQ + params.offsetY + (s * lx) + (c * ly);
        double ox = 0.0;
        double oy = 0.0;
        if (!PerspectivePlaneProject(frame, p, q, ox, oy)) {
            return false;
        }
        samples[i] = StrokeTransformPoint{.x = ox, .y = oy};
    }
    out = StrokeBezierWarpFromSamples(samples);
    return true;
}

[[nodiscard]] StrokeTransform TransformPlanePixelMatrix(const TransformState& transform,
                                                        const StrokeTransform& curPlaneQuad) noexcept {
    if (transform.plane == PerspectivePlane::None) {
        return curPlaneQuad;
    }
    return TransformCompose(curPlaneQuad, transform.planeFromSource);
}

// Where the transform puts the point of the source box half its size from the center along each axis times `handle`.
[[nodiscard]] CanvasPoint TransformPoint(const StrokeTransform& transform, const SelectionBounds& source,
                                         double handleX, double handleY) noexcept {
    const double x = ((source.minX + source.maxX) * 0.5) + (handleX * (source.maxX - source.minX) * 0.5);
    const double y = ((source.minY + source.maxY) * 0.5) + (handleY * (source.maxY - source.minY) * 0.5);
    const StrokeTransformPoint to = StrokeTransformApply(transform, x, y);
    return CanvasPoint{.x = to.x, .y = to.y};
}

void TransformApplyPlane(PerspectivePlane plane) noexcept {
    AppState& app = gAppState;
    if (!AppTransforming()) {
        return;
    }
    CanvasState& canvas = app.canvases[app.stroke.canvas];
    const Ruler* persp = AppActivePerspectiveRuler(canvas);
    if (!persp && plane != PerspectivePlane::None) {
        return;
    }
    TransformState& transform = app.transform;
    const SelectionBounds& srcBounds = app.stroke.selectionBefore;
    const StrokeTransform curPixels = app.stroke.transform;

    if (plane == PerspectivePlane::None) {
        // Return to 2D bounding box without touching the current pixels.
        TransformParams nextParams{};
        if (curPixels != StrokeTransform{}) {
            nextParams.distort = curPixels;
        }
        transform.plane = PerspectivePlane::None;
        transform.planeFrame = {};
        transform.planeBounds = {};
        transform.planeFromSource = {};
        transform.planeSourcePQ = {};
        transform.planeSourcePQValid = false;
        transform.params = nextParams;
        transform.start = nextParams;
        return;
    }

    // Treat `plane` as the ground-truth 3D plane that the current selection already lies on.
    const StrokeBezierWarp& curWarp = app.stroke.warp;
    const CanvasPoint curCenter =
        curWarp.active
            ? [&]() noexcept {
                  const StrokeTransformPoint pt = StrokeBezierWarpEval(curWarp, 0.5, 0.5);
                  return CanvasPoint{.x = pt.x, .y = pt.y};
              }()
            : TransformPoint(curPixels, srcBounds, 0.0, 0.0);
    const PerspectivePlaneFrame frame = PerspectivePlaneBuild(persp->perspective, plane, curCenter.x, curCenter.y);
    if (!frame.valid) {
        return;
    }

    // Fit the perspective cage tightly around the current selection without warping any pixels, and capture the 4x4
    // source samples in plane space so fisheye moves/scales/rotations bend pixels along the curved rails.
    SelectionBounds planeBounds{
        .minX = std::numeric_limits<double>::max(),
        .minY = std::numeric_limits<double>::max(),
        .maxX = std::numeric_limits<double>::lowest(),
        .maxY = std::numeric_limits<double>::lowest(),
    };
    std::array<StrokeTransformPoint, 16> sourcePQ{};
    bool allOk = true;
    for (std::size_t r = 0; r < 4 && allOk; ++r) {
        const double v = static_cast<double>(r) / 3.0;
        const double hy = (v * 2.0) - 1.0;
        for (std::size_t col = 0; col < 4; ++col) {
            const double u = static_cast<double>(col) / 3.0;
            const double hx = (u * 2.0) - 1.0;
            const CanvasPoint pt = curWarp.active
                                     ? [&]() noexcept {
                                           const StrokeTransformPoint wp = StrokeBezierWarpEval(curWarp, u, v);
                                           return CanvasPoint{.x = wp.x, .y = wp.y};
                                       }()
                                     : TransformPoint(curPixels, srcBounds, hx, hy);
            double p = 0.0;
            double q = 0.0;
            if (!PerspectivePlaneUnproject(frame, pt.x, pt.y, p, q)) {
                allOk = false;
                break;
            }
            sourcePQ[(r * 4) + col] = StrokeTransformPoint{.x = p, .y = q};
            planeBounds.minX = std::min(planeBounds.minX, p);
            planeBounds.maxX = std::max(planeBounds.maxX, p);
            planeBounds.minY = std::min(planeBounds.minY, q);
            planeBounds.maxY = std::max(planeBounds.maxY, q);
        }
    }
    if (!allOk || (planeBounds.maxX - planeBounds.minX) < 1.0 || (planeBounds.maxY - planeBounds.minY) < 1.0) {
        const double halfW = std::max((srcBounds.maxX - srcBounds.minX) * 0.5, 1.0);
        const double halfH = std::max((srcBounds.maxY - srcBounds.minY) * 0.5, 1.0);
        planeBounds = SelectionBounds{.minX = -halfW, .minY = -halfH, .maxX = halfW, .maxY = halfH};
        allOk = false;
    }

    const TransformParams identity{};
    StrokeTransform baseQuad{};
    if (!TransformPlaneQuad(identity, planeBounds, frame, baseQuad)) {
        return;
    }
    // At identity params, baseQuad * planeFromSource == curPixels (zero pixel change).
    transform.plane = plane;
    transform.planeFrame = frame;
    transform.planeBounds = planeBounds;
    transform.planeFromSource = TransformCompose(TransformInverse(baseQuad), curPixels);
    transform.planeSourcePQ = sourcePQ;
    transform.planeSourcePQValid = allOk;
    transform.params = identity;
    transform.start = identity;
}

void TransformCyclePlane(int delta) noexcept {
    if (!AppTransforming()) {
        return;
    }
    constexpr int kCount = static_cast<int>(PerspectivePlane::Count_);
    const int step = delta >= 0 ? 1 : -1;
    const auto nextPlane =
        static_cast<PerspectivePlane>((static_cast<int>(gAppState.transform.plane) + step + kCount) % kCount);
    TransformApplyPlane(nextPlane);
}

struct TransformHit {
    TransformDrag drag;
    std::int8_t handleX;
    std::int8_t handleY;
};

// A handle within reach of the pointer scales, or with Ctrl in transform mode moves alone; else inside the box moves
// and outside turns.
[[nodiscard]] TransformHit TransformHitTest(const TransformBox& box, CanvasPoint point) noexcept {
    const double reach =
        kTransformHandleReachDips / std::max(std::abs(gAppState.canvasViews[box.view].viewport.zoomX), 1e-6f);
    const bool distort =
        AppTransforming() && !gAppState.transform.held && HasAnyFlag(gAppState.keyMods, KeyMod::Ctrl);
    for (std::int8_t y = -1; y <= 1; ++y) {
        for (std::int8_t x = -1; x <= 1; ++x) {
            if (x == 0 && y == 0) {
                continue;
            }
            const CanvasPoint handle = box.cageWarp.active
                                         ? [&]() noexcept {
                                               const StrokeTransformPoint wp = StrokeBezierWarpEval(
                                                   box.cageWarp, (static_cast<double>(x) + 1.0) * 0.5,
                                                   (static_cast<double>(y) + 1.0) * 0.5);
                                               return CanvasPoint{.x = wp.x, .y = wp.y};
                                           }()
                                         : TransformPoint(box.transform, box.source, x, y);
            if (std::hypot(point.x - handle.x, point.y - handle.y) <= reach) {
                return TransformHit{
                    .drag = distort ? TransformDrag::Distort : TransformDrag::Scale, .handleX = x, .handleY = y};
            }
        }
    }
    if (box.cageWarp.active && AppTransforming() && gAppState.transform.planeFrame.valid) {
        const TransformState& tr = gAppState.transform;
        double p = 0.0;
        double q = 0.0;
        bool inside = false;
        if (PerspectivePlaneUnproject(tr.planeFrame, point.x, point.y, p, q)) {
            const double centerP = (tr.planeBounds.minX + tr.planeBounds.maxX) * 0.5;
            const double centerQ = (tr.planeBounds.minY + tr.planeBounds.maxY) * 0.5;
            const double halfW = (tr.planeBounds.maxX - tr.planeBounds.minX) * 0.5 * std::abs(tr.params.scaleX);
            const double halfH = (tr.planeBounds.maxY - tr.planeBounds.minY) * 0.5 * std::abs(tr.params.scaleY);
            const double relP = p - (centerP + tr.params.offsetX);
            const double relQ = q - (centerQ + tr.params.offsetY);
            const double c = std::cos(tr.params.rotation);
            const double s = std::sin(tr.params.rotation);
            const double lx = (c * relP) + (s * relQ);
            const double ly = (-s * relP) + (c * relQ);
            inside = std::abs(lx) <= halfW && std::abs(ly) <= halfH;
        }
        return TransformHit{.drag = inside ? TransformDrag::Move : TransformDrag::Rotate, .handleX = 0, .handleY = 0};
    }
    const StrokeTransform inverse = TransformInverse(box.transform);
    const double w = (inverse.wx * point.x) + (inverse.wy * point.y) + inverse.w;
    const StrokeTransformPoint from = StrokeTransformApply(inverse, point.x, point.y);
    const bool inside = w > 0.0 && from.x >= box.source.minX && from.x <= box.source.maxX && from.y >= box.source.minY
                     && from.y <= box.source.maxY;
    return TransformHit{.drag = inside ? TransformDrag::Move : TransformDrag::Rotate, .handleX = 0, .handleY = 0};
}

// The resize arrow closest to the direction from the box's center to the handle, as the view shows it.
[[nodiscard]] WindowCursor TransformResizeCursor(const TransformBox& box, std::int8_t handleX,
                                                 std::int8_t handleY) noexcept {
    const Viewport& viewport = gAppState.canvasViews[box.view].viewport;
    const CanvasPoint center = TransformPoint(box.transform, box.source, 0.0, 0.0);
    const CanvasPoint handle = TransformPoint(box.transform, box.source, handleX, handleY);
    const double dx = handle.x - center.x;
    const double dy = handle.y - center.y;
    const double c = std::cos(static_cast<double>(viewport.rot));
    const double s = std::sin(static_cast<double>(viewport.rot));
    const double screenX = ((dx * c) - (dy * s)) * viewport.zoomX;
    const double screenY = ((dx * s) + (dy * c)) * viewport.zoomY;
    double angle = std::atan2(screenY, screenX);
    if (angle < 0.0) {
        angle += std::numbers::pi;
    }
    constexpr std::array kCursors = {WindowCursor::ResizeEW, WindowCursor::ResizeNWSE, WindowCursor::ResizeNS,
                                     WindowCursor::ResizeNESW};
    return kCursors[static_cast<std::size_t>(std::lround(angle / (std::numbers::pi / 4.0))) % kCursors.size()];
}

// The drag's, or what a press there would start.
[[nodiscard]] WindowCursor TransformCursor(const TransformBox& box) noexcept {
    const TransformState& transform = gAppState.transform;
    if (box.warp.active) {
        if (AppTransforming() && transform.drag != TransformDrag::None) {
            return WindowCursor::Move;
        }
        const auto point = CanvasPointUnderPointer(box.view, 1.0f);
        if (!point) {
            return WindowCursor::Arrow;
        }
        const double hitRadius =
            kTransformHandleReachDips / std::max(std::abs(gAppState.canvasViews[box.view].viewport.zoomX), 1e-6f);
        const double hitR2 = hitRadius * hitRadius;
        for (std::size_t i = 0; i < 16; ++i) {
            const double dx = point->x - box.warp.pts[i].x;
            const double dy = point->y - box.warp.pts[i].y;
            if (dx * dx + dy * dy <= hitR2) {
                return WindowCursor::Move;
            }
        }
        const SelectionBounds wb = StrokeBezierWarpBounds(box.warp);
        if (point->x >= wb.minX && point->x <= wb.maxX && point->y >= wb.minY && point->y <= wb.maxY) {
            return WindowCursor::Move;
        }
        return WindowCursor::Arrow;
    }
    TransformHit hit{.drag = TransformDrag::None, .handleX = 0, .handleY = 0};
    if (AppTransforming()) {
        hit = TransformHit{.drag = transform.drag, .handleX = transform.handleX, .handleY = transform.handleY};
    }
    if (hit.drag == TransformDrag::None) {
        const auto point = CanvasPointUnderPointer(box.view, 1.0f);
        if (!point) {
            return WindowCursor::Arrow;
        }
        hit = TransformHitTest(box, CanvasPoint{.x = point->x, .y = point->y});
    }
    switch (hit.drag) {
        case TransformDrag::Move:
            return WindowCursor::Move;
        case TransformDrag::Scale:
        case TransformDrag::Distort:
            return TransformResizeCursor(box, hit.handleX, hit.handleY);
        case TransformDrag::Rotate:
        case TransformDrag::None:
            break;
    }
    return WindowCursor::Arrow;
}

// Nearest multiple of 50% at or above 50%, else nearest power of two (25%, 12.5%, ...), keeping the sign.
[[nodiscard]] double TransformScaleSnap(double scale) noexcept {
    const double abs = std::abs(scale);
    if (abs < kTransformScaleMin) {
        return std::copysign(kTransformScaleMin, scale);
    }
    const double snapped = abs >= kTransformScaleSnap
                             ? std::round(abs / kTransformScaleSnap) * kTransformScaleSnap
                             : std::exp2(std::round(std::log2(abs)));
    return std::copysign(std::max(snapped, kTransformScaleMin), scale);
}

// The drag from its start to `point`. A move snaps to whole texels, and with Alt locks to the view's horizontal or
// vertical axis. Scaling keeps the opposite handle in place, and with Shift on a corner the box's proportions; Alt
// snaps scaling to 50% steps (powers of two below) and turning to 15 degrees. A handle moved alone takes its corner,
// or the two of its edge, with the pointer while the others stay.
void TransformDragTo(CanvasPoint point) noexcept {
    ZoneScopedN("TransformDragTo");
    AppState& app = gAppState;
    TransformState& transform = app.transform;
    const SelectionBounds& source = app.stroke.selectionBefore;
    const TransformParams& start = transform.start;
    const bool shift = HasAnyFlag(app.keyMods, KeyMod::Shift);
    const bool alt = HasAnyFlag(app.keyMods, KeyMod::Alt);
    const double width = source.maxX - source.minX;
    const double height = source.maxY - source.minY;
    const double hx = transform.handleX;
    const double hy = transform.handleY;
    if (transform.warpActive) {
        double dx = point.x - transform.pointerStartX;
        double dy = point.y - transform.pointerStartY;
        if (alt) {
            if (std::abs(dx) >= std::abs(dy)) {
                dy = 0.0;
            } else {
                dx = 0.0;
            }
        }
        StrokeBezierWarp next = transform.warpStart;
        const bool independent = HasAnyFlag(app.keyMods, KeyMod::Ctrl);
        if (transform.warpPoint < 0) {
            for (StrokeTransformPoint& pt : next.pts) {
                pt.x += dx;
                pt.y += dy;
            }
        } else {
            const int idx = transform.warpPoint;
            const int r = idx / 4;
            const int c = idx % 4;
            next.pts[static_cast<std::size_t>(idx)].x += dx;
            next.pts[static_cast<std::size_t>(idx)].y += dy;
            const bool isCorner = (r == 0 || r == 3) && (c == 0 || c == 3);
            if (isCorner && !independent) {
                // Move adjacent edge tangent handles with the corner and gently follow with the adjacent interior point.
                const int adjC = c == 0 ? 1 : 2;
                const int adjR = r == 0 ? 1 : 2;
                next.pts[static_cast<std::size_t>((r * 4) + adjC)].x += dx;
                next.pts[static_cast<std::size_t>((r * 4) + adjC)].y += dy;
                next.pts[static_cast<std::size_t>((adjR * 4) + c)].x += dx;
                next.pts[static_cast<std::size_t>((adjR * 4) + c)].y += dy;
                next.pts[static_cast<std::size_t>((adjR * 4) + adjC)].x += dx * 0.5;
                next.pts[static_cast<std::size_t>((adjR * 4) + adjC)].y += dy * 0.5;
            } else if (!isCorner && (r == 0 || r == 3 || c == 0 || c == 3) && !independent) {
                // Edge tangent handle: gently pull the adjacent interior control point so the surface stays smooth.
                const int inR = r == 0 ? 1 : (r == 3 ? 2 : r);
                const int inC = c == 0 ? 1 : (c == 3 ? 2 : c);
                next.pts[static_cast<std::size_t>((inR * 4) + inC)].x += dx * 0.5;
                next.pts[static_cast<std::size_t>((inR * 4) + inC)].y += dy * 0.5;
            }
        }
        CanvasState& canvas = app.canvases[app.stroke.canvas];
        const bool wasModified = canvas.modified;
        StrokeWarpTo(next);
        canvas.selectionBounds = StrokeBezierWarpBounds(next);
        CanvasEdited(canvas.id, wasModified);
        return;
    }
    if (transform.planeFrame.valid) {
        const PerspectivePlaneFrame& frame = transform.planeFrame;
        const SelectionBounds& pBounds = transform.planeBounds;
        const double pWidth = pBounds.maxX - pBounds.minX;
        const double pHeight = pBounds.maxY - pBounds.minY;
        const double centerP = (pBounds.minX + pBounds.maxX) * 0.5;
        const double centerQ = (pBounds.minY + pBounds.maxY) * 0.5;
        TransformParams params = start;
        const double c = std::cos(start.rotation);
        const double s = std::sin(start.rotation);
        if (transform.drag == TransformDrag::Rotate) {
            // Drive the 3D in-plane rotation around the plane's fixed normal using the screen-space angle around the
            // projected box center so dragging never stalls or jumps near the horizon.
            double boxCx = 0.0;
            double boxCy = 0.0;
            if (!PerspectivePlaneProject(frame, centerP + start.offsetX, centerQ + start.offsetY, boxCx, boxCy)) {
                return;
            }
            const double deltaAngle = std::atan2(point.y - boxCy, point.x - boxCx)
                                    - std::atan2(transform.pointerStartY - boxCy, transform.pointerStartX - boxCx);
            double sign = 1.0;
            double ux = 0.0;
            double uy = 0.0;
            double vx = 0.0;
            double vy = 0.0;
            if (PerspectivePlaneProject(frame, centerP + start.offsetX + 1.0, centerQ + start.offsetY, ux, uy)
                && PerspectivePlaneProject(frame, centerP + start.offsetX, centerQ + start.offsetY + 1.0, vx, vy)) {
                const double cross = ((ux - boxCx) * (vy - boxCy)) - ((uy - boxCy) * (vx - boxCx));
                if (cross < 0.0) {
                    sign = -1.0;
                }
            }
            params.rotation = start.rotation + (deltaAngle * sign);
            if (alt) {
                params.rotation = std::round(params.rotation / kTransformRotationSnap) * kTransformRotationSnap;
            }
        } else if (transform.drag == TransformDrag::Distort) {
            constexpr std::array<std::array<std::int8_t, 2>, 4> kCorners = {{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}};
            StrokeTransform before{};
            if (!TransformPlaneQuad(start, pBounds, frame, before)) {
                return;
            }
            TransformParams flatStart = start;
            flatStart.distort = {};
            StrokeTransform flatBase{};
            if (!TransformPlaneQuad(flatStart, pBounds, frame, flatBase)) {
                return;
            }
            std::array<CanvasPoint, 4> corners{};
            for (std::size_t i = 0; i < kCorners.size(); ++i) {
                corners[i] = TransformPoint(before, pBounds, kCorners[i][0], kCorners[i][1]);
                if ((transform.handleX == 0 || kCorners[i][0] == transform.handleX)
                    && (transform.handleY == 0 || kCorners[i][1] == transform.handleY)) {
                    corners[i].x += point.x - transform.pointerStartX;
                    corners[i].y += point.y - transform.pointerStartY;
                }
            }
            const StrokeTransform quad = TransformQuad(pBounds, corners);
            if (!TransformLiftable(quad, pBounds)) {
                return;
            }
            params.distort = TransformCompose(TransformInverse(flatBase), quad);
        } else {
            double curP = 0.0;
            double curQ = 0.0;
            double startP = 0.0;
            double startQ = 0.0;
            if (!PerspectivePlaneUnproject(frame, point.x, point.y, curP, curQ)
                || !PerspectivePlaneUnproject(frame, transform.pointerStartX, transform.pointerStartY, startP,
                                              startQ)) {
                return;
            }
            switch (transform.drag) {
                case TransformDrag::Move: {
                    double dp = curP - startP;
                    double dq = curQ - startQ;
                    if (alt) {
                        if (std::abs(dp) >= std::abs(dq)) {
                            dq = 0.0;
                        } else {
                            dp = 0.0;
                        }
                    }
                    params.offsetX = start.offsetX + dp;
                    params.offsetY = start.offsetY + dq;
                    break;
                }
                case TransformDrag::Scale: {
                    const double anchorLx = -hx * start.scaleX * pWidth * 0.5;
                    const double anchorLy = -hy * start.scaleY * pHeight * 0.5;
                    const double anchorP = centerP + start.offsetX + (c * anchorLx) - (s * anchorLy);
                    const double anchorQ = centerQ + start.offsetY + (s * anchorLx) + (c * anchorLy);
                    const double relP = curP - anchorP;
                    const double relQ = curQ - anchorQ;
                    const double dx = (c * relP) + (s * relQ);
                    const double dy = (-s * relP) + (c * relQ);
                    if (hx != 0.0) {
                        params.scaleX = dx / (hx * pWidth);
                    }
                    if (hy != 0.0) {
                        params.scaleY = dy / (hy * pHeight);
                    }
                    if (shift && hx != 0.0 && hy != 0.0) {
                        const double vx = start.scaleX * hx * pWidth;
                        const double vy = start.scaleY * hy * pHeight;
                        const double along = ((dx * vx) + (dy * vy)) / ((vx * vx) + (vy * vy));
                        params.scaleX = start.scaleX * along;
                        params.scaleY = start.scaleY * along;
                        if (alt) {
                            if (std::abs(start.scaleX) >= std::abs(start.scaleY)) {
                                params.scaleX = TransformScaleSnap(params.scaleX);
                                params.scaleY = start.scaleY * (params.scaleX / start.scaleX);
                            } else {
                                params.scaleY = TransformScaleSnap(params.scaleY);
                                params.scaleX = start.scaleX * (params.scaleY / start.scaleY);
                            }
                        }
                    } else if (alt) {
                        if (hx != 0.0) {
                            params.scaleX = TransformScaleSnap(params.scaleX);
                        }
                        if (hy != 0.0) {
                            params.scaleY = TransformScaleSnap(params.scaleY);
                        }
                    }
                    const auto clampScale = [](double sc) {
                        return std::abs(sc) < kTransformScaleMin ? std::copysign(kTransformScaleMin, sc) : sc;
                    };
                    params.scaleX = clampScale(params.scaleX);
                    params.scaleY = clampScale(params.scaleY);
                    const double halfX = params.scaleX * hx * pWidth * 0.5;
                    const double halfY = params.scaleY * hy * pHeight * 0.5;
                    params.offsetX = anchorP + (c * halfX) - (s * halfY) - centerP;
                    params.offsetY = anchorQ + (s * halfX) + (c * halfY) - centerQ;
                    break;
                }
                case TransformDrag::Rotate:
                case TransformDrag::Distort:
                case TransformDrag::None:
                    return;
            }
        }
        if (frame.fisheye > 1e-4 && transform.planeSourcePQValid && transform.drag != TransformDrag::Distort) {
            StrokeBezierWarp pixelWarp{};
            if (!TransformPlanePixelWarp(params, pBounds, transform.planeSourcePQ, frame, pixelWarp)) {
                return;
            }
            transform.params = params;
            CanvasState& canvas = app.canvases[app.stroke.canvas];
            const bool wasModified = canvas.modified;
            StrokeWarpTo(pixelWarp);
            canvas.selectionBounds = StrokeBezierWarpBounds(pixelWarp);
            CanvasEdited(canvas.id, wasModified);
            return;
        }
        StrokeTransform curPlaneQuad{};
        if (!TransformPlaneQuad(params, pBounds, frame, curPlaneQuad)) {
            return;
        }
        const StrokeTransform pixelMatrix = TransformPlanePixelMatrix(transform, curPlaneQuad);
        if (!TransformLiftable(pixelMatrix, source)) {
            return;
        }
        transform.params = params;
        CanvasState& canvas = app.canvases[app.stroke.canvas];
        const bool wasModified = canvas.modified;
        StrokeTransformTo(pixelMatrix);
        canvas.selectionBounds = StrokeTransformBounds(pixelMatrix, source);
        CanvasEdited(canvas.id, wasModified);
        return;
    }
    TransformParams flat = start;
    flat.distort = {};
    const StrokeTransform affine = TransformMatrix(flat, source);
    // The pointers taken out of the distortion, so the handles and the center are where they would be without it.
    const StrokeTransform unproject = TransformCompose(affine, TransformInverse(TransformMatrix(start, source)));
    const StrokeTransformPoint flatPoint = StrokeTransformApply(unproject, point.x, point.y);
    const StrokeTransformPoint flatStart =
        StrokeTransformApply(unproject, transform.pointerStartX, transform.pointerStartY);
    const CanvasPoint center = TransformPoint(affine, source, 0.0, 0.0);
    const double c = std::cos(start.rotation);
    const double s = std::sin(start.rotation);
    // Turned back into the box's axes.
    const auto unturn = [&](double x, double y) {
        return CanvasPoint{.x = (c * x) + (s * y), .y = (c * y) - (s * x)};
    };
    TransformParams params = start;
    switch (transform.drag) {
        case TransformDrag::Move: {
            double dx = point.x - transform.pointerStartX;
            double dy = point.y - transform.pointerStartY;
            if (alt) {
                const double rot = static_cast<double>(app.canvasViews[app.stroke.view].viewport.rot);
                const double vc = std::cos(rot);
                const double vs = std::sin(rot);
                const double vx = (dx * vc) - (dy * vs);
                const double vy = (dx * vs) + (dy * vc);
                if (std::abs(vx) >= std::abs(vy)) {
                    dx = vx * vc;
                    dy = -vx * vs;
                } else {
                    dx = vy * vs;
                    dy = vy * vc;
                }
            }
            // Whole texels: a move alone then lands every texel on one, with nothing resampled.
            params.offsetX = std::round(start.offsetX + dx);
            params.offsetY = std::round(start.offsetY + dy);
            break;
        }
        case TransformDrag::Rotate:
            params.rotation = start.rotation + std::atan2(flatPoint.y - center.y, flatPoint.x - center.x)
                            - std::atan2(flatStart.y - center.y, flatStart.x - center.x);
            if (alt) {
                params.rotation = std::round(params.rotation / kTransformRotationSnap) * kTransformRotationSnap;
            }
            break;
        case TransformDrag::Scale: {
            const CanvasPoint anchor = TransformPoint(affine, source, -hx, -hy);
            const CanvasPoint turned = unturn(flatPoint.x - anchor.x, flatPoint.y - anchor.y);
            const double dx = turned.x;
            const double dy = turned.y;
            if (hx != 0.0) {
                params.scaleX = dx / (hx * width);
            }
            if (hy != 0.0) {
                params.scaleY = dy / (hy * height);
            }
            if (shift && hx != 0.0 && hy != 0.0) {
                const double vx = start.scaleX * hx * width;
                const double vy = start.scaleY * hy * height;
                const double along = ((dx * vx) + (dy * vy)) / ((vx * vx) + (vy * vy));
                params.scaleX = start.scaleX * along;
                params.scaleY = start.scaleY * along;
                if (alt) {
                    if (std::abs(start.scaleX) >= std::abs(start.scaleY)) {
                        params.scaleX = TransformScaleSnap(params.scaleX);
                        params.scaleY = start.scaleY * (params.scaleX / start.scaleX);
                    } else {
                        params.scaleY = TransformScaleSnap(params.scaleY);
                        params.scaleX = start.scaleX * (params.scaleY / start.scaleY);
                    }
                }
            } else if (alt) {
                if (hx != 0.0) {
                    params.scaleX = TransformScaleSnap(params.scaleX);
                }
                if (hy != 0.0) {
                    params.scaleY = TransformScaleSnap(params.scaleY);
                }
            }
            const auto clamp = [](double scale) {
                return std::abs(scale) < kTransformScaleMin ? std::copysign(kTransformScaleMin, scale) : scale;
            };
            params.scaleX = clamp(params.scaleX);
            params.scaleY = clamp(params.scaleY);
            // The center is half the new box from the anchor.
            const double halfX = params.scaleX * hx * width * 0.5;
            const double halfY = params.scaleY * hy * height * 0.5;
            params.offsetX = anchor.x + (c * halfX) - (s * halfY) - ((source.minX + source.maxX) * 0.5);
            params.offsetY = anchor.y + (s * halfX) + (c * halfY) - ((source.minY + source.maxY) * 0.5);
            break;
        }
        case TransformDrag::Distort: {
            constexpr std::array<std::array<std::int8_t, 2>, 4> kCorners = {{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}};
            const StrokeTransform before = TransformMatrix(start, source);
            std::array<CanvasPoint, 4> corners{};
            for (std::size_t i = 0; i < kCorners.size(); ++i) {
                corners[i] = TransformPoint(before, source, kCorners[i][0], kCorners[i][1]);
                if ((transform.handleX == 0 || kCorners[i][0] == transform.handleX)
                    && (transform.handleY == 0 || kCorners[i][1] == transform.handleY)) {
                    corners[i].x += point.x - transform.pointerStartX;
                    corners[i].y += point.y - transform.pointerStartY;
                }
            }
            const StrokeTransform quad = TransformQuad(source, corners);
            if (!TransformLiftable(quad, source)) {
                return;
            }
            params.distort = TransformCompose(TransformInverse(affine), quad);
            break;
        }
        case TransformDrag::None:
            return;
    }
    transform.params = params;
    const StrokeTransform matrix = TransformMatrix(params, source);
    CanvasState& canvas = app.canvases[app.stroke.canvas];
    const bool wasModified = canvas.modified;
    StrokeTransformTo(matrix);
    canvas.selectionBounds = StrokeTransformBounds(matrix, source);
    CanvasEdited(canvas.id, wasModified);
}

// With Ctrl held, a left press over a view showing the selection's box starts transforming it.
[[nodiscard]] bool TransformHoldBegin(const Event& event, bool uiWants) noexcept {
    if (event.type != EventType::Button || event.button.button != Button::Left
        || event.button.inputState != InputState::Press || uiWants || AppTransforming()
        || !AppTransformBox(event.button.window)) {
        return false;
    }
    if (!AppTransformMode(event.button.window) || !AppTransforming()) {
        return false;
    }
    gAppState.transform.held = true;
    return true;
}

// A transform begun with Ctrl held is applied once Ctrl is up and no drag is left.
void TransformHoldEnd() noexcept {
    const TransformState& transform = gAppState.transform;
    if (AppTransforming() && transform.held && transform.drag == TransformDrag::None
        && !HasAnyFlag(gAppState.keyMods, KeyMod::Ctrl)) {
        AppTransformEnd(true);
    }
}

// While a selection is transformed, left drags over its view go to the handles, see TransformHitTest. Returns true
// when the event belongs to the transform.
[[nodiscard]] bool TransformEvent(const Event& event, bool uiWants) noexcept {
    if (!AppTransforming() && !TransformHoldBegin(event, uiWants)) {
        return false;
    }
    ZoneScopedN("TransformEvent");
    AppState& app = gAppState;
    TransformState& transform = app.transform;
    const CanvasView view = app.stroke.view;
    switch (event.type) {
        case EventType::Button: {
            if (event.button.button != Button::Left) {
                return false;
            }
            if (event.button.inputState == InputState::Release) {
                const bool dragging = std::exchange(transform.drag, TransformDrag::None) != TransformDrag::None;
                TransformHoldEnd();
                return dragging;
            }
            if (event.button.inputState != InputState::Press || uiWants
                || WindowCanvasView(event.button.window) != view) {
                return false;
            }
            const auto point = CanvasPointUnderPointer(view, 1.0f);
            if (!point) {
                return false;
            }
            const auto box = AppTransformBox(event.button.window);
            if (!box) {
                return false;
            }
            if (transform.warpActive && box->warp.active) {
                const double reach =
                    kTransformHandleReachDips / std::max(std::abs(app.canvasViews[view].viewport.zoomX), 1e-6f);
                // Priority: corners (0, 3, 12, 15), then edge handles, then interior points.
                constexpr std::array<std::int8_t, 16> kOrder = {0, 3, 12, 15, 1, 2, 4, 7, 8, 11, 13, 14, 5, 6, 9, 10};
                std::int8_t hitPt = -1;
                double bestDist = reach;
                for (const std::int8_t idx : kOrder) {
                    const StrokeTransformPoint& pt = box->warp.pts[static_cast<std::size_t>(idx)];
                    const double d = std::hypot(point->x - pt.x, point->y - pt.y);
                    if (d <= bestDist) {
                        bestDist = d;
                        hitPt = idx;
                    }
                }
                const SelectionBounds bounds = StrokeBezierWarpBounds(box->warp);
                const bool insideBounds = point->x >= bounds.minX && point->x <= bounds.maxX && point->y >= bounds.minY
                                       && point->y <= bounds.maxY;
                if (hitPt < 0 && !insideBounds) {
                    return false;
                }
                transform.drag = TransformDrag::Move;
                transform.warpPoint = hitPt;
                transform.warpStart = box->warp;
                transform.pointerStartX = point->x;
                transform.pointerStartY = point->y;
                return true;
            }
            const TransformHit hit = TransformHitTest(*box, CanvasPoint{.x = point->x, .y = point->y});
            transform.drag = hit.drag;
            transform.handleX = hit.handleX;
            transform.handleY = hit.handleY;
            transform.start = transform.params;
            transform.pointerStartX = point->x;
            transform.pointerStartY = point->y;
            return true;
        }
        case EventType::Pointer: {
            if (transform.drag == TransformDrag::None || app.canvasViews[view].window != event.pointer.window) {
                return false;
            }
            if (const auto point = CanvasPointUnderPointer(view, 1.0f)) {
                TransformDragTo(CanvasPoint{.x = point->x, .y = point->y});
            }
            return true;
        }
        case EventType::Key:
            TransformHoldEnd();
            if (!uiWants && event.key.inputState == InputState::Press && transform.drag == TransformDrag::None
                && event.key.key == Key::W && event.key.keyMods == KeyMod::None) {
                AppTransformToggleWarp(event.key.window);
                return true;
            }
            if (!uiWants && event.key.inputState == InputState::Press && transform.drag == TransformDrag::None
                && !transform.warpActive && (event.key.key == Key::Left || event.key.key == Key::Right)
                && event.key.keyMods == KeyMod::None) {
                const CanvasState& canvas = app.canvases[app.stroke.canvas];
                if (AppActivePerspectiveRuler(canvas) != nullptr) {
                    TransformCyclePlane(event.key.key == Key::Right ? 1 : -1);
                    return true;
                }
            }
            if (transform.drag == TransformDrag::Move || transform.drag == TransformDrag::Scale
                || transform.drag == TransformDrag::Rotate) {
                if (const auto point = CanvasPointUnderPointer(view, 1.0f)) {
                    TransformDragTo(CanvasPoint{.x = point->x, .y = point->y});
                }
            }
            return false;
        case EventType::WindowFocus:
            if (!event.windowFocus.focused) {
                transform.drag = TransformDrag::None;
                if (transform.held) {
                    AppTransformEnd(true);
                }
            }
            return false;
        default:
            return false;
    }
}

// The resize arrow closest to the handle direction in screen space, accounting for rotation and flips.
[[nodiscard]] WindowCursor ExportZoneResizeCursor(const Viewport& viewport, std::int8_t handleX,
                                                  std::int8_t handleY) noexcept {
    const double dx = static_cast<double>(handleX);
    const double dy = static_cast<double>(handleY);
    const double c = std::cos(static_cast<double>(viewport.rot));
    const double s = std::sin(static_cast<double>(viewport.rot));
    const double screenX = ((dx * c) - (dy * s)) * viewport.zoomX;
    const double screenY = ((dx * s) + (dy * c)) * viewport.zoomY;
    double angle = std::atan2(screenY, screenX);
    if (angle < 0.0) {
        angle += std::numbers::pi;
    }
    constexpr std::array kCursors = {WindowCursor::ResizeEW, WindowCursor::ResizeNWSE, WindowCursor::ResizeNS,
                                     WindowCursor::ResizeNESW};
    return kCursors[static_cast<std::size_t>(std::lround(angle / (std::numbers::pi / 4.0))) % kCursors.size()];
}

[[nodiscard]] WindowCursor ExportZoneCursor(CanvasView view) noexcept {
    const AppState& app = gAppState;
    const CanvasViewState& viewState = app.canvasViews[view];
    const ExportZoneDragState& drag = app.exportZoneDrag;
    if (drag.mode == ExportZoneDragMode::Resize && drag.view == view) {
        return ExportZoneResizeCursor(viewState.viewport, drag.handleX, drag.handleY);
    }
    if (drag.mode == ExportZoneDragMode::Move && drag.view == view) {
        return WindowCursor::Move;
    }
    if (drag.mode == ExportZoneDragMode::Create && drag.view == view) {
        return WindowCursor::Crosshair;
    }
    const auto point = CanvasPointUnderPointer(view, 1.0f);
    if (!point) {
        return WindowCursor::Arrow;
    }
    const double reach = kTransformHandleReachDips / std::max(std::abs(viewState.viewport.zoomX), 1e-6f);
    const ExportZoneHit hit =
        ExportZoneHitTest(app.canvases[viewState.canvas].exportZones, point->x, point->y, reach);
    switch (hit.mode) {
        case ExportZoneDragMode::Resize:
            return ExportZoneResizeCursor(viewState.viewport, hit.handleX, hit.handleY);
        case ExportZoneDragMode::Move:
            return WindowCursor::Move;
        case ExportZoneDragMode::Create:
        case ExportZoneDragMode::None:
            break;
    }
    return WindowCursor::Crosshair;
}

// The UI's cursor over the UI. Over the canvas: navigation's while Space is held, the transform's over its box, a
// crosshair with a Color tool, none with a Layer tool, the brush outline showing where the paint or erase lands, else
// the arrow. Zoom drags right or up, like the NE-SW arrow; rotation has no system cursor.
[[nodiscard]] WindowCursor AppCursor(Window window) noexcept {
    ZoneScopedN("AppCursor");
    const AppState& app = gAppState;
    if (app.brushAdjust.mode != BrushAdjustMode::None && app.canvasViews[app.brushAdjust.view].window == window) {
        return WindowCursor::Arrow;
    }
    if (const auto ui = UiCursor(window)) {
        return *ui;
    }
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return WindowCursor::Arrow;
    }
    NavigateMode mode = NavigateMode::None;
    if (app.navigate.mode != NavigateMode::None && app.navigate.view == view) {
        mode = app.navigate.mode;
    } else if (app.spaceDown) {
        mode = NavigateModeFromMods(app.keyMods);
    }
    switch (mode) {
        case NavigateMode::Pan:
            return WindowCursor::Move;
        case NavigateMode::Zoom:
            return WindowCursor::ResizeNESW;
        case NavigateMode::Rotate:
            return WindowCursor::Arrow;
        case NavigateMode::None:
            break;
    }
    if (const auto box = AppTransformBox(window)) {
        return TransformCursor(*box);
    }
    if (app.eyedropper.view != kCanvasViewInvalid || (app.stroke.canvas == kCanvasInvalid && AppEyedropperActive())) {
        return WindowCursor::Crosshair;
    }
    if (ToolCurrent(app.tools).target == ToolTarget::ExportZone) {
        return ExportZoneCursor(view);
    }
    if (ToolCurrent(app.tools).target == ToolTarget::Ruler) {
        const CanvasViewState& viewState = app.canvasViews[view];
        const RulerDragState& drag = app.rulerDrag;
        if (drag.mode == RulerDragMode::Handle && drag.view == view) {
            return WindowCursor::Hand;
        }
        if (drag.mode == RulerDragMode::Move && drag.view == view) {
            return WindowCursor::Move;
        }
        if (drag.mode == RulerDragMode::Create && drag.view == view) {
            return WindowCursor::Crosshair;
        }
        if (const auto point = CanvasPointUnderPointer(view, 1.0f)) {
            const double invZoom = 1.0 / std::max(static_cast<double>(std::abs(viewState.viewport.zoomX)), 1e-6);
            const RulerHit hit =
                RulerHitTest(app.canvases[viewState.canvas].rulers, point->x, point->y, kRulerHandleReachDips * invZoom,
                             kRulerLineReachDips * invZoom, kRulerRadialHandleDips * invZoom);
            if (hit.mode == RulerDragMode::Handle) {
                return WindowCursor::Hand;
            }
            if (hit.mode == RulerDragMode::Move) {
                return WindowCursor::Move;
            }
        }
        return WindowCursor::Crosshair;
    }
    return ToolCurrent(app.tools).target == ToolTarget::Layer ? WindowCursor::None : WindowCursor::Arrow;
}

// The current tool's brush under the pointer, over the canvas only: not over the UI, while navigating, or while
// adjusting the brush, which shows its own. While painting or erasing, the radius the stroke paints at now.
[[nodiscard]] BrushOutlineState BrushOutline(Window window) noexcept {
    ZoneScopedN("BrushOutline");
    const AppState& app = gAppState;
    const CanvasView view = app.stroke.canvas != kCanvasInvalid && app.canvasViews[app.stroke.view].window == window
                              ? app.stroke.view
                              : WindowViewUnderPointer(window);
    const auto windowState = WindowGetState(window);
    // A selection has no brush.
    const bool isLiquifyTool = ToolCurrent(app.tools).target == ToolTarget::Liquify;
    if (view == kCanvasViewInvalid || !windowState || !windowState->hovered || UiCursor(window) || app.spaceDown
        || app.navigate.mode != NavigateMode::None || app.brushAdjust.mode != BrushAdjustMode::None
        || (((ToolCurrent(app.tools).target != ToolTarget::Layer && !isLiquifyTool) || AppEyedropperActive())
            && app.stroke.canvas == kCanvasInvalid)
        || app.eyedropper.view != kCanvasViewInvalid
        || (app.stroke.canvas != kCanvasInvalid && app.stroke.shape != StrokeShape::Brush
            && app.stroke.shape != StrokeShape::Liquify)
        || AppTransformBox(window) || AppColorAdjusting()) {
        return {};
    }
    const float scale = std::abs(app.canvasViews[view].viewport.zoomX) * windowState->dpiScale;
    const StrokeState& stroke = app.stroke;
    const bool painting = stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.view == view;
    float radius = 0.0f;
    if (painting && stroke.shape == StrokeShape::Liquify) {
        radius = stroke.liquifyRadius;
    } else if (!painting && isLiquifyTool) {
        radius = ToolCurrent(app.tools).liquifyRadius;
    } else if (painting) {
        radius =
            StrokeStampAt(app.tools.shaders[stroke.shader].brush, stroke.brush, stroke.curves, stroke.inputs).radius;
    } else {
        const BrushState& brush = ToolCurrent(app.tools).brush;
        std::array<float, kMdslCurveFloats> curves{};
        BrushCurvesBake(brush, curves);
        radius = StrokeStampAt(ToolSource(app.tools, ToolCurrent(app.tools)), brush, curves,
                               MdslDab{
                                   .pressure = 1.0f,
                                   .tiltX = app.pointerTiltX,
                                   .tiltY = app.pointerTiltY,
                                   .velocityX = 0.0f,
                                   .velocityY = 0.0f,
                                   .directionX = 1.0f,
                                   .directionY = 0.0f,
                                   .random = 0.5f,
                                   .along = 0.0f,
                                   .time = 0.0f,
                               })
                     .radius;
    }
    float outlineX = app.pointerX;
    float outlineY = app.pointerY;
    const bool pathBrush =
        painting ? stroke.shape == StrokeShape::Brush
                 : (ToolCurrent(app.tools).target == ToolTarget::Layer && ToolCurrent(app.tools).shape == ToolShape::Path);
    if (pathBrush) {
        if (const auto point = CanvasPointUnderPointer(view, 1.0f)) {
            const RulerSnap snap = AppRulerSnapForView(view, point->x, point->y, painting ? app.strokeRulerId : 0);
            if (snap.snapped) {
                const CanvasViewState& viewState = app.canvasViews[view];
                const Viewport& viewport = viewState.viewport;
                const float c = std::cos(viewport.rot);
                const float s = std::sin(viewport.rot);
                const float centerX =
                    static_cast<float>(viewState.rect.x) + std::floor(static_cast<float>(viewState.rect.width) * 0.5f);
                const float centerY =
                    static_cast<float>(viewState.rect.y) + std::floor(static_cast<float>(viewState.rect.height) * 0.5f);
                const auto dx = static_cast<float>(snap.x - viewport.posX);
                const auto dy = static_cast<float>(snap.y - viewport.posY);
                outlineX = centerX + (((dx * c) - (dy * s)) * viewport.zoomX * windowState->dpiScale);
                outlineY = centerY + (((dx * s) + (dy * c)) * viewport.zoomY * windowState->dpiScale);
            }
        }
    }
    return BrushOutlineState{
        .x = outlineX,
        .y = outlineY,
        .radius = radius * scale,
        .lineWidth = std::max(1.0f, std::round(windowState->dpiScale)),
        .shown = true,
    };
}

// The color moves to the front of the recent ones.
void ColorRecentPush(ToolsState& tools, Color::Srgb color) noexcept {
    std::erase_if(tools.recentColors, [color](const Color::Srgb& recent) {
        return recent.r == color.r && recent.g == color.g && recent.b == color.b && recent.a == color.a;
    });
    tools.recentColors.insert(tools.recentColors.begin(), color);
    if (tools.recentColors.size() > kRecentColorsMax) {
        tools.recentColors.resize(kRecentColorsMax);
    }
}

[[nodiscard]] StrokeBeginInfo StrokeBeginInfoFromTool(CanvasView view, StrokePoint point) noexcept {
    const ToolsState& tools = gAppState.tools;
    const ToolState& tool = ToolCurrent(tools);
    const CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[view].canvas];
    if (tool.target == ToolTarget::Liquify) {
        std::vector<Layer> targets = LayersSelectedPaintable(canvas);
        const Layer primary = targets.empty() ? canvas.activeLayer : targets.front();
        return StrokeBeginInfo{
            .brush = {},
            .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
            .point = point,
            .layer = primary,
            .layers = std::move(targets),
            .view = view,
            .mode = StrokeMode::Paint,
            .blendMode = BlendMode::Normal,
            .shape = StrokeShape::Liquify,
            .liquifyMode = tool.liquifyMode,
            .liquifyRadius = tool.liquifyRadius,
            .liquifyStrength = tool.liquifyStrength,
            .liquifyHardness = tool.liquifyHardness,
        };
    }
    const Layer layer = canvas.activeLayer;
    // Erasing creates no tile where there is none.
    const bool erase = tool.blendMode == BlendMode::Erase;
    constexpr std::array kShapes = {StrokeShape::Brush, StrokeShape::FillRect, StrokeShape::FillLasso};
    return StrokeBeginInfo{
        .brush = tool.brush,
        .color = erase ? Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f} : tools.colors[tools.colorSlot],
        .point = point,
        .smoothing = tool.smoothing,
        .smoothingTail = tool.smoothingTail,
        .layer = layer,
        .view = view,
        .mode = erase ? StrokeMode::Erase : StrokeMode::Paint,
        .blendMode = erase ? BlendMode::Normal : tool.blendMode,
        .shape = kShapes[std::to_underlying(tool.shape)],
        .shader = tool.shader,
    };
}

// The tool's operation, or the held selection.op binding's (Shift adds, Alt subtracts, Shift+Alt intersects by
// default).
[[nodiscard]] SelectionOp SelectionOpHeld() noexcept {
    SelectionOp op = ToolCurrent(gAppState.tools).selectionOp;
    const KeymapState& keymap = gAppState.keymap;
    if (const std::int32_t held = KeymapHeld(keymap, ActionId::SelectionOp, ActionContext::Canvas, gAppState.keyMods);
        held >= 0 && keymap.bindings[static_cast<std::size_t>(held)].arg < std::to_underlying(SelectionOp::Count_)) {
        op = static_cast<SelectionOp>(keymap.bindings[static_cast<std::size_t>(held)].arg);
    }
    return op;
}

// A rectangle into the canvas's selection by SelectionOpHeld. Nothing when no layer id is left for the selection's
// mask.
[[nodiscard]] std::optional<StrokeBeginInfo> SelectionBeginInfo(CanvasView view, StrokePoint point,
                                                                StrokeShape shape) noexcept {
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[view].canvas];
    const Layer layer = LayerSelectionTake(canvas);
    if (layer == kLayerInvalid) {
        return std::nullopt;
    }
    constexpr std::array<StrokeMode, std::to_underlying(SelectionOp::Count_)> kModes = {
        StrokeMode::Replace, StrokeMode::Paint, StrokeMode::Erase, StrokeMode::Intersect, StrokeMode::Exclude,
    };
    const StrokeMode mode = kModes[std::to_underlying(SelectionOpHeld())];
    return StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = point,
        .layer = layer,
        .view = view,
        .mode = mode,
        .blendMode = BlendMode::Normal,
        .shape = shape,
    };
}

// While a stroke of the selection goes on, its canvas's bounds follow the rectangle, or the lasso's box: they are it in
// place of the selection, grow to it when adding or excluding, shrink to it when intersecting, and stay as they were
// when removing, which may leave them too wide. A lasso of fewer than 3 points selects nothing.
void SelectionBoundsFollow() noexcept {
    const StrokeState& stroke = gAppState.stroke;
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    if (stroke.layer != canvas.selection) {
        return;
    }
    SelectionBounds rect{
        .minX = std::min(stroke.first.x, stroke.last.x),
        .minY = std::min(stroke.first.y, stroke.last.y),
        .maxX = std::max(stroke.first.x, stroke.last.x),
        .maxY = std::max(stroke.first.y, stroke.last.y),
    };
    if (stroke.shape == StrokeShape::Lasso || (stroke.shape == StrokeShape::Rect && !stroke.symmetries.empty())) {
        rect = {};
        if (stroke.dabs.size() >= 3) {
            const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
            const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
            rect = SelectionBounds{
                .minX = originX + std::ranges::min(stroke.dabs, {}, &StrokeDab::x).x,
                .minY = originY + std::ranges::min(stroke.dabs, {}, &StrokeDab::y).y,
                .maxX = originX + std::ranges::max(stroke.dabs, {}, &StrokeDab::x).x,
                .maxY = originY + std::ranges::max(stroke.dabs, {}, &StrokeDab::y).y,
            };
        }
    }
    const SelectionBounds& before = stroke.selectionBefore;
    switch (stroke.mode) {
        case StrokeMode::Replace:
            canvas.selectionBounds = rect;
            break;
        case StrokeMode::Intersect:
            canvas.selectionBounds = SelectionBounds{
                .minX = std::max(before.minX, rect.minX),
                .minY = std::max(before.minY, rect.minY),
                .maxX = std::min(before.maxX, rect.maxX),
                .maxY = std::min(before.maxY, rect.maxY),
            };
            if (SelectionEmpty(canvas.selectionBounds)) {
                canvas.selectionBounds = {};
            }
            break;
        case StrokeMode::Paint:
        case StrokeMode::Exclude:
            if (SelectionEmpty(before) || SelectionEmpty(rect)) {
                canvas.selectionBounds = SelectionEmpty(rect) ? before : rect;
            } else {
                canvas.selectionBounds = SelectionBounds{
                    .minX = std::min(before.minX, rect.minX),
                    .minY = std::min(before.minY, rect.minY),
                    .maxX = std::max(before.maxX, rect.maxX),
                    .maxY = std::max(before.maxY, rect.maxY),
                };
            }
            break;
        case StrokeMode::Erase:
            if (stroke.shape == StrokeShape::Rect && stroke.symmetries.empty() && rect.minX <= before.minX
                && rect.minY <= before.minY && rect.maxX >= before.maxX && rect.maxY >= before.maxY) {
                canvas.selectionBounds = {};
            } else {
                canvas.selectionBounds = before;
            }
            break;
    }
}

// One tile of the pasted image into an upload slot's memory, RGBA8 rows of the tile; transparent around the image.
// False when the image is transparent all over it.
[[nodiscard]] bool PasteTileFill(const PasteState& paste, TileGridPos gridPos, std::byte* memory) noexcept {
    constexpr std::int64_t kSize = kTileSize;
    const std::int64_t tileX = std::int64_t{gridPos.x} * kSize;
    const std::int64_t tileY = std::int64_t{gridPos.y} * kSize;
    const std::int64_t left = std::max(paste.x, tileX);
    const std::int64_t right = std::min(paste.x + paste.width, tileX + kSize);
    const std::int64_t top = std::max(paste.y, tileY);
    const std::int64_t bottom = std::min(paste.y + paste.height, tileY + kSize);
    std::memset(memory, 0, static_cast<std::size_t>(kSize * kSize * 4));
    bool opaque = false;
    for (std::int64_t y = top; y < bottom; ++y) {
        const std::byte* from = paste.pixels.data() + ((((y - paste.y) * paste.width) + (left - paste.x)) * 4);
        std::memcpy(memory + ((((y - tileY) * kSize) + (left - tileX)) * 4), from,
                    static_cast<std::size_t>((right - left) * 4));
        for (std::int64_t i = 3; i < (right - left) * 4 && !opaque; i += 4) {
            opaque = from[i] != std::byte{0};
        }
    }
    return opaque;
}

// edit.paste: the clipboard's image into a new layer above the active one, at 100% centered on the view. PasteUpdate
// uploads it, selects it and opens a transform.
void AppPaste(Window window) noexcept {
    ZoneScopedN("AppPaste");
    if (ActionBlocked(window, ActionId::EditPaste, 0) != Text::Count_) {
        return;
    }
    auto image = PlatformClipboardImage();
    if (!image) {
        MIDORI_LOG_WARN("paste: {}", ErrorMessage(image.error()));
        return;
    }
    const CanvasView view = WindowCanvasView(window);
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[view].canvas];
    const Layer before = canvas.activeLayer;
    AppLayerNew(window, false);
    if (canvas.activeLayer == before) {
        return;
    }
    // Centered on the view, unless it is this app's last copy and where it came from shows, as Photoshop does.
    const Viewport& viewport = gAppState.canvasViews[view].viewport;
    std::int64_t x = std::llround(viewport.posX - (image->width * 0.5));
    std::int64_t y = std::llround(viewport.posY - (image->height * 0.5));
    if (const CopyState& copy = gAppState.copy; copy.copied && copy.sequence == PlatformClipboardSequence()
                                                && copy.width == image->width && copy.height == image->height) {
        // The view's bounds on the canvas, at any rotation.
        const auto windowState = WindowGetState(window);
        const CanvasViewRect& rect = gAppState.canvasViews[view].rect;
        const double halfWidth = windowState ? rect.width / windowState->dpiScale * 0.5 : 0.0;
        const double halfHeight = windowState ? rect.height / windowState->dpiScale * 0.5 : 0.0;
        const double c = std::abs(std::cos(static_cast<double>(viewport.rot)));
        const double s = std::abs(std::sin(static_cast<double>(viewport.rot)));
        const double reachX = ((c * halfWidth) + (s * halfHeight)) / std::abs(viewport.zoomX);
        const double reachY = ((s * halfWidth) + (c * halfHeight)) / std::abs(viewport.zoomY);
        const bool shown =
            static_cast<double>(copy.x)<viewport.posX + reachX&& static_cast<double>(copy.x + copy.width)> viewport.posX
                - reachX
            && static_cast<double>(copy.y)<viewport.posY + reachY&& static_cast<double>(copy.y + copy.height)> viewport
                       .posY
                   - reachY;
        if (shown) {
            x = copy.x;
            y = copy.y;
        }
    }
    PasteState paste{
        .pixels = std::move(image->pixels),
        .remaining = {},
        .x = x,
        .y = y,
        .width = image->width,
        .height = image->height,
        .window = window,
        .canvas = canvas.id,
        .layer = canvas.activeLayer,
        .selected = false,
    };
    const auto tileOf = [](std::int64_t pos) {
        return static_cast<TileAxis>(pos >= 0 ? pos / kTileSize : ((pos + 1) / kTileSize) - 1);
    };
    for (TileAxis tileY = tileOf(paste.y); tileY <= tileOf(paste.y + paste.height - 1); ++tileY) {
        for (TileAxis tileX = tileOf(paste.x); tileX <= tileOf(paste.x + paste.width - 1); ++tileX) {
            paste.remaining.push_back(TileGridPos{.x = tileX, .y = tileY});
        }
    }
    gAppState.paste = std::move(paste);
}

// The paste in progress, once per update before streaming places the uploads: its tiles go to the free upload slots as
// new Modified tiles of its layer, Loaded once copied; once all are, the selection becomes its rectangle; once that
// stroke is done, a transform opens on it. Dropped when its window, canvas or layer goes.
void PasteUpdate() noexcept {
    PasteState& paste = gAppState.paste;
    if (paste.canvas == kCanvasInvalid) {
        return;
    }
    ZoneScopedN("PasteUpdate");
    CanvasState& canvas = gAppState.canvases[paste.canvas];
    const CanvasView view = WindowCanvasView(paste.window);
    if (canvas.id != paste.canvas || view == kCanvasViewInvalid || gAppState.canvasViews[view].canvas != paste.canvas
        || HasAnyFlag(canvas.layers[paste.layer].flags, LayerFlags::Deleted)) {
        paste = {};
        return;
    }
    auto& slots = gAppState.transfers.uploads;
    const bool wasModified = canvas.modified;
    while (!paste.remaining.empty()) {
        const auto free = std::ranges::find(slots, TileSlotState::Free, &TileSlot::state);
        if (free == slots.end()) {
            break;
        }
        const auto slot = static_cast<TileTransferSlot>(free - slots.begin());
        const TileGridPos gridPos = paste.remaining.back();
        paste.remaining.pop_back();
        if (!PasteTileFill(paste, gridPos, GraphicsTileUploadMemory(slot))) {
            continue;
        }
        const TileKey key = TileKeyMake(paste.layer, 0, gridPos);
        TileInsert(canvas, key, kTileAtlasCellInvalid).transfer = TileTransfer::Load;
        LayerCompositesTouch(canvas, key);
        *free = TileSlot{
            .fence = 0, .key = key, .cell = kTileAtlasCellInvalid, .canvas = canvas.id, .state = TileSlotState::Ready};
        canvas.modified = true;
    }
    CanvasEdited(canvas.id, wasModified);
    const bool loading = std::ranges::any_of(canvas.tiles, [&](const TileState& tile) {
        return TileKeyLayer(tile.key) == paste.layer && HasAnyFlag(tile.transfer, TileTransfer::Load);
    });
    if (!paste.remaining.empty() || loading || gAppState.stroke.canvas != kCanvasInvalid
        || canvas.history.pending != 0) {
        return;
    }
    if (!paste.selected) {
        const Layer selection = LayerSelectionTake(canvas);
        if (selection == kLayerInvalid) {
            paste = {};
            return;
        }
        const auto x = static_cast<double>(paste.x);
        const auto y = static_cast<double>(paste.y);
        const double right = x + paste.width;
        const double bottom = y + paste.height;
        StrokeBegin(StrokeBeginInfo{
            .brush = {},
            .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
            .point = {.x = x, .y = y, .pressure = 1.0f},
            .layer = selection,
            .view = view,
            .mode = StrokeMode::Replace,
            .blendMode = BlendMode::Normal,
            .shape = StrokeShape::Rect,
        });
        StrokeTo(StrokePoint{.x = right, .y = bottom, .pressure = 1.0f});
        StrokeEnd();
        canvas.selectionBounds = SelectionBounds{.minX = x, .minY = y, .maxX = right, .maxY = bottom};
        paste.selected = true;
        return;
    }
    const Window window = paste.window;
    const bool active = canvas.activeLayer == paste.layer;
    paste = {};
    if (active) {
        if (const auto res = AppTransformMode(window); !res) {
            MIDORI_LOG_WARN("paste: no transform: {}", ErrorMessage(res.error()));
        }
    }
}

// selection.clear: a Replace stroke with no dab clears every tile of the mask, as one undo step.
void SelectionClear(Window window) noexcept {
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid || gAppState.stroke.canvas != kCanvasInvalid) {
        return;
    }
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[view].canvas];
    if (canvas.selection == kLayerInvalid || SelectionEmpty(canvas.selectionBounds) || canvas.history.pending != 0
        || canvas.merge.result != kLayerInvalid) {
        return;
    }
    const bool wasModified = canvas.modified;
    StrokeBegin(StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = {},
        .layer = canvas.selection,
        .view = view,
        .mode = StrokeMode::Replace,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::Rect,
    });
    canvas.selectionBounds = {};
    StrokeEnd();
    CanvasEdited(canvas.id, wasModified);
}

// selection.delete: an Erase stroke of one rectangle over the selection's bounds, which the selection clips, as one
// undo step. A texel larger each side, so its antialiased edge leaves the selection's own.
void SelectionDelete(Window window) noexcept {
    if (ActionBlocked(window, ActionId::SelectionDelete, 0) != Text::Count_) {
        return;
    }
    const CanvasView view = WindowCanvasView(window);
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[view].canvas];
    if (canvas.history.pending != 0) {
        return;
    }
    const SelectionBounds& bounds = canvas.selectionBounds;
    const bool wasModified = canvas.modified;
    StrokeBegin(StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = {.x = bounds.minX - 1.0, .y = bounds.minY - 1.0, .pressure = 1.0f},
        .layer = canvas.activeLayer,
        .view = view,
        .mode = StrokeMode::Erase,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::Rect,
    });
    StrokeTo(StrokePoint{.x = bounds.maxX + 1.0, .y = bounds.maxY + 1.0, .pressure = 1.0f});
    StrokeEnd();
    CanvasEdited(canvas.id, wasModified);
}

// edit.copy and edit.cut: the active layer's pixels times the selection's coverage, over the selection's bounds, to the
// clipboard. Read a row of tiles at a time, so memory stays bounded whatever the selection. Cut then deletes them.
void AppCopy(Window window, bool cut) noexcept {
    ZoneScopedN("AppCopy");
    if (ActionBlocked(window, cut ? ActionId::EditCut : ActionId::EditCopy, 0) != Text::Count_) {
        return;
    }
    const CanvasState& canvas = *WindowCanvas(window);
    const SelectionBounds& bounds = canvas.selectionBounds;
    const auto minX = static_cast<std::int64_t>(std::floor(bounds.minX));
    const auto minY = static_cast<std::int64_t>(std::floor(bounds.minY));
    const auto maxX = static_cast<std::int64_t>(std::ceil(bounds.maxX));
    const auto maxY = static_cast<std::int64_t>(std::ceil(bounds.maxY));
    if (maxX - minX > kPlatformImageSideMax || maxY - minY > kPlatformImageSideMax) {
        MIDORI_LOG_WARN("copy: {}x{} is too large", maxX - minX, maxY - minY);
        return;
    }
    PlatformImage image{
        .pixels = std::vector<std::byte>(static_cast<std::size_t>((maxX - minX) * (maxY - minY) * 4)),
        .width = static_cast<std::uint32_t>(maxX - minX),
        .height = static_cast<std::uint32_t>(maxY - minY),
    };
    const auto tileOf = [](std::int64_t pos) {
        return static_cast<TileAxis>(pos >= 0 ? pos / kTileSize : ((pos + 1) / kTileSize) - 1);
    };
    constexpr std::int64_t kSize = kTileSize;
    const TileAxis firstX = tileOf(minX);
    const auto columns = static_cast<std::size_t>(tileOf(maxX - 1) - firstX + 1);
    const std::size_t tileBytes = TileBytes(canvas.pixelFormat);
    // Per column, the layer's tile then the selection's.
    std::vector<TileKey> keys(columns * 2);
    std::vector<std::byte> pixels(keys.size() * tileBytes);
    for (TileAxis tileRow = tileOf(minY); tileRow <= tileOf(maxY - 1); ++tileRow) {
        for (std::size_t c = 0; c < columns; ++c) {
            const TileGridPos gridPos{.x = static_cast<TileAxis>(firstX + static_cast<TileAxis>(c)), .y = tileRow};
            keys[c * 2] = TileKeyMake(canvas.activeLayer, 0, gridPos);
            keys[(c * 2) + 1] = TileKeyMake(canvas.selection, 0, gridPos);
        }
        if (const auto res = CanvasTilesGet(canvas, keys, pixels); !res) {
            MIDORI_LOG_ERROR("copy: {}", ErrorMessage(res.error()));
            return;
        }
        const std::int64_t tileY = std::int64_t{tileRow} * kSize;
        for (std::size_t c = 0; c < columns; ++c) {
            const std::byte* layer = pixels.data() + (c * 2 * tileBytes);
            const std::byte* mask = layer + tileBytes;
            const std::int64_t tileX = (std::int64_t{firstX} + static_cast<std::int64_t>(c)) * kSize;
            for (std::int64_t y = std::max(minY, tileY); y < std::min(maxY, tileY + kSize); ++y) {
                for (std::int64_t x = std::max(minX, tileX); x < std::min(maxX, tileX + kSize); ++x) {
                    const auto texel = static_cast<std::size_t>((((y - tileY) * kSize) + (x - tileX)) * 4);
                    const unsigned coverage = std::to_integer<unsigned>(mask[texel + 3]);
                    std::byte* out = image.pixels.data() + ((((y - minY) * image.width) + (x - minX)) * 4);
                    for (std::size_t channel = 0; channel < 4; ++channel) {
                        out[channel] = static_cast<std::byte>(
                            ((std::to_integer<unsigned>(layer[texel + channel]) * coverage) + 127) / 255);
                    }
                }
            }
        }
    }
    if (const auto res = PlatformClipboardSetImage(window, image); !res) {
        MIDORI_LOG_ERROR("copy: {}", ErrorMessage(res.error()));
        return;
    }
    gAppState.copy = CopyState{
        .x = minX,
        .y = minY,
        .width = image.width,
        .height = image.height,
        .sequence = PlatformClipboardSequence(),
        .copied = true,
    };
    if (cut) {
        SelectionDelete(window);
    }
}

// Grid positions of the root composites an export wants at once.
constexpr std::size_t kExportWindow = 16;

// A layer `folder` shows, through shown folders, has a tile at `gridPos`: its composite there has content, as
// CompositePrepare decides.
[[nodiscard]] bool FolderShowsTile(const CanvasState& canvas, Layer folder, TileKey gridPos) noexcept {
    const Layer top = canvas.layerHeights[folder];
    const int bottom = static_cast<int>(top) - canvas.layers[folder].descendants;
    for (int h = static_cast<int>(top) - 1; h >= bottom;
         h -= canvas.layers[canvas.layersOrder[static_cast<std::size_t>(h)]].descendants + 1) {
        const Layer child = canvas.layersOrder[static_cast<std::size_t>(h)];
        const LayerState& layer = canvas.layers[child];
        if (HasAnyFlag(layer.flags, LayerFlags::Hidden) || layer.opacity <= 0.0f) {
            continue;
        }
        if (HasAnyFlag(layer.flags, LayerFlags::Folder)
                ? FolderShowsTile(canvas, child, gridPos)
                : canvas.tileIndices.contains(TileGridPosLayerKey(gridPos, child))) {
            return true;
        }
    }
    return false;
}

// The grid positions where a layer in the order has a level-0 tile, as a box; false when there are none.
[[nodiscard]] bool CanvasDrawnGrid(const CanvasState& canvas, TileGridPos& min, TileGridPos& max) noexcept {
    bool any = false;
    for (const TileState& tile : canvas.tiles) {
        const Layer layer = TileKeyLayer(tile.key);
        if (TileKeyMip(tile.key) != 0 || HasAnyFlag(tile.flags, TileFlags::Composite)
            || canvas.layerHeights[layer] == kLayerInvalid
            || HasAnyFlag(canvas.layers[layer].flags, LayerFlags::Mask)) {
            continue;
        }
        const TileGridPos pos = TileKeyGridPos(tile.key);
        min = any ? TileGridPos{.x = std::min(min.x, pos.x), .y = std::min(min.y, pos.y)} : pos;
        max = any ? TileGridPos{.x = std::max(max.x, pos.x), .y = std::max(max.y, pos.y)} : pos;
        any = true;
    }
    return any;
}

// What an export covers: the selection's bounds, times its coverage, an export zone's exact bounds, or else every tile
// drawn, cropped to what shows once composited. Canvas texels, max exclusive.
struct ExportRegion {
    std::int64_t minX;
    std::int64_t minY;
    std::int64_t maxX;
    std::int64_t maxY;
    bool masked;
    bool crop{true};
};

// False when nothing is drawn and nothing selected.
[[nodiscard]] bool ExportRegionGet(const CanvasState& canvas, ExportRegion& region) noexcept {
    region.masked = canvas.selection != kLayerInvalid && !SelectionEmpty(canvas.selectionBounds);
    region.crop = !region.masked;
    if (region.masked) {
        region.minX = static_cast<std::int64_t>(std::floor(canvas.selectionBounds.minX));
        region.minY = static_cast<std::int64_t>(std::floor(canvas.selectionBounds.minY));
        region.maxX = static_cast<std::int64_t>(std::ceil(canvas.selectionBounds.maxX));
        region.maxY = static_cast<std::int64_t>(std::ceil(canvas.selectionBounds.maxY));
        return true;
    }
    TileGridPos min{};
    TileGridPos max{};
    if (!CanvasDrawnGrid(canvas, min, max)) {
        return false;
    }
    region.minX = std::int64_t{min.x} * kTileSize;
    region.minY = std::int64_t{min.y} * kTileSize;
    region.maxX = (std::int64_t{max.x} + 1) * kTileSize;
    region.maxY = (std::int64_t{max.y} + 1) * kTileSize;
    return true;
}

// ExportUpdate then writes `path` over the next updates, with `background` under it (alpha 0 leaves it transparent).
void ExportStart(Window window, const CanvasState& canvas, const ExportRegion& region, std::filesystem::path path,
                 Color::Srgb background, float ppi = 0.0f) noexcept {
    const auto tileOf = [](std::int64_t pos) {
        return static_cast<TileAxis>(pos >= 0 ? pos / kTileSize : ((pos + 1) / kTileSize) - 1);
    };
    ExportState& job = gAppState.exporting;
    job = ExportState{
        .path = std::move(path),
        .pixels = std::vector<std::byte>(
            static_cast<std::size_t>((region.maxX - region.minX) * (region.maxY - region.minY) * 4)),
        .remaining = {},
        .x = region.minX,
        .y = region.minY,
        .width = static_cast<std::uint32_t>(region.maxX - region.minX),
        .height = static_cast<std::uint32_t>(region.maxY - region.minY),
        .background = background,
        .canvas = canvas.id,
        .window = window,
        .masked = region.masked,
        .crop = region.crop,
        .ppi = ppi,
    };
    for (TileAxis y = tileOf(region.minY); y <= tileOf(region.maxY - 1); ++y) {
        for (TileAxis x = tileOf(region.minX); x <= tileOf(region.maxX - 1); ++x) {
            job.remaining.push_back(TileKeyMake(0, 0, TileGridPos{.x = x, .y = y}));
        }
    }
}

void ExportQueuePump() noexcept {
    while (gAppState.exporting.canvas == kCanvasInvalid && !gAppState.exportQueue.empty()) {
        ExportJob next = std::move(gAppState.exportQueue.front());
        gAppState.exportQueue.erase(gAppState.exportQueue.begin());
        if (next.canvas >= kCanvasMax || gAppState.canvases[next.canvas].id != next.canvas) {
            continue;
        }
        const ExportRegion region{
            .minX = next.x,
            .minY = next.y,
            .maxX = next.x + static_cast<std::int64_t>(next.width),
            .maxY = next.y + static_cast<std::int64_t>(next.height),
            .masked = next.masked,
            .crop = next.crop,
        };
        ExportStart(next.window, gAppState.canvases[next.canvas], region, std::move(next.path), next.background,
                    next.ppi);
        break;
    }
}

// canvas.export: asks for a PNG file, then exports the ExportRegion. The dialog's check box puts the background colour
// under it, as the view shows it; unchecked, the image keeps its alpha.
void AppExport(Window window) noexcept {
    ZoneScopedN("AppExport");
    if (ActionBlocked(window, ActionId::CanvasExport, 0) != Text::Count_) {
        return;
    }
    const CanvasState& canvas = *WindowCanvas(window);
    ExportRegion region{};
    if (!ExportRegionGet(canvas, region)) {
        return;
    }
    if (region.maxX - region.minX > kPlatformImageSideMax || region.maxY - region.minY > kPlatformImageSideMax) {
        AppError(window, TextFormat(Text::ErrorExport, CanvasName(canvas).c_str()), Error::ImageTooLarge);
        return;
    }
    std::filesystem::path initial =
        canvas.path.empty()
            ? std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(TextGet(Text::Untitled))))
            : canvas.path;
    initial.replace_extension(".png");
    gAppState.modal = true;
    const auto path = DialogFileSave(DialogFileInfo{
        .initial = initial,
        .typeName = TextGet(Text::ExportFileType),
        .extension = "png",
        .check = TextGet(Text::ExportBackground),
        .checked = &gAppState.exportBackground,
        .window = window,
    });
    gAppState.modal = false;
    if (!path) {
        AppError(window, TextGet(Text::ErrorFileDialog), path.error());
        return;
    }
    if (!path->empty()) {
        ExportStart(window, canvas, region, *path,
                    gAppState.exportBackground ? canvas.backgroundColor : Color::Srgb{});
    }
}

// Opens a save dialog for an export zone's output PNG path and stores the result on the zone. False when canceled or
// failed.
[[nodiscard]] bool ExportZoneBrowseDialog(Window window, Canvas canvasId, std::uint32_t zoneId) noexcept {
    if (canvasId >= kCanvasMax || gAppState.canvases[canvasId].id != canvasId) {
        return false;
    }
    CanvasState& canvas = gAppState.canvases[canvasId];
    ExportZone* zone = ExportZoneFind(canvas.exportZones, zoneId);
    if (!zone) {
        return false;
    }
    std::filesystem::path initial = ExportZoneResolvePath(zone->path, canvas.path);
    if (initial.empty()) {
        const std::string fallback = std::format("export-zone-{}.png", zone->id);
        initial = canvas.path.empty() ? std::filesystem::path(std::u8string(fallback.begin(), fallback.end()))
                                      : canvas.path.parent_path() / std::u8string(fallback.begin(), fallback.end());
    }
    bool background = zone->background;
    gAppState.modal = true;
    const auto path = DialogFileSave(DialogFileInfo{
        .initial = initial,
        .typeName = TextGet(Text::ExportFileType),
        .extension = "png",
        .check = TextGet(Text::ExportBackground),
        .checked = &background,
        .window = window,
    });
    gAppState.modal = false;
    if (!path) {
        AppError(window, TextGet(Text::ErrorFileDialog), path.error());
        return false;
    }
    if (path->empty()) {
        return false;
    }
    if (gAppState.canvases[canvasId].id != canvasId) {
        return false;
    }
    ExportZone* updated = ExportZoneFind(gAppState.canvases[canvasId].exportZones, zoneId);
    if (!updated) {
        return false;
    }
    const bool wasModified = gAppState.canvases[canvasId].modified;
    updated->path = *path;
    updated->background = background;
    gAppState.canvases[canvasId].modified = true;
    CanvasEdited(canvasId, wasModified);
    return true;
}

void AppExportZoneBrowse(Window window, std::uint32_t zoneId) noexcept {
    ZoneScopedN("AppExportZoneBrowse");
    if (ActionBlocked(window, ActionId::ExportZoneBrowse, zoneId) != Text::Count_) {
        return;
    }
    const CanvasState* canvas = WindowCanvas(window);
    if (canvas) {
        static_cast<void>(ExportZoneBrowseDialog(window, canvas->id, zoneId));
    }
}

void AppExportZoneExport(Window window, std::uint32_t zoneId) noexcept {
    ZoneScopedN("AppExportZoneExport");
    if (ActionBlocked(window, ActionId::ExportZoneExport, zoneId) != Text::Count_) {
        return;
    }
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const Canvas canvasId = canvas->id;
    ExportZone* zone = ExportZoneFind(canvas->exportZones, zoneId);
    if (!zone) {
        return;
    }
    if (zone->path.empty()) {
        if (!ExportZoneBrowseDialog(window, canvasId, zoneId)) {
            return;
        }
        if (gAppState.canvases[canvasId].id != canvasId) {
            return;
        }
        zone = ExportZoneFind(gAppState.canvases[canvasId].exportZones, zoneId);
        if (!zone || zone->path.empty()) {
            return;
        }
    }
    const CanvasState& current = gAppState.canvases[canvasId];
    const ExportZoneBounds bounds = ExportZoneExportBounds(*zone);
    const ExportRegion region{
        .minX = bounds.x,
        .minY = bounds.y,
        .maxX = bounds.x + static_cast<std::int64_t>(bounds.width),
        .maxY = bounds.y + static_cast<std::int64_t>(bounds.height),
        .masked = false,
        .crop = false,
    };
    ExportStart(window, current, region, ExportZoneResolvePath(zone->path, current.path),
                zone->background ? current.backgroundColor : Color::Srgb{}, zone->ppi);
}

void AppExportZoneExportSelected(Window window) noexcept {
    ZoneScopedN("AppExportZoneExportSelected");
    if (ActionBlocked(window, ActionId::ExportZoneExportSelected, 0) != Text::Count_) {
        return;
    }
    const CanvasState& canvas = *WindowCanvas(window);
    for (const ExportZone& zone : canvas.exportZones) {
        if (!zone.selected) {
            continue;
        }
        const ExportZoneBounds bounds = ExportZoneExportBounds(zone);
        gAppState.exportQueue.push_back(ExportJob{
            .path = ExportZoneResolvePath(zone.path, canvas.path),
            .x = bounds.x,
            .y = bounds.y,
            .width = bounds.width,
            .height = bounds.height,
            .background = zone.background ? canvas.backgroundColor : Color::Srgb{},
            .canvas = canvas.id,
            .window = window,
            .masked = false,
            .crop = false,
            .ppi = zone.ppi,
        });
    }
    ExportQueuePump();
}

void AppExportZoneFocus(Window window, std::uint32_t zoneId) noexcept {
    ZoneScopedN("AppExportZoneFocus");
    AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    const auto windowState = WindowGetState(window);
    if (view == kCanvasViewInvalid || !windowState) {
        return;
    }
    const CanvasState& canvas = app.canvases[app.canvasViews[view].canvas];
    const ExportZone* zone = ExportZoneFind(canvas.exportZones, zoneId);
    if (!zone) {
        return;
    }
    const Viewport& viewport = app.canvasViews[view].viewport;
    const double width = static_cast<double>(zone->width);
    const double height = static_cast<double>(zone->height);
    const double c = std::abs(std::cos(viewport.rot));
    const double s = std::abs(std::sin(viewport.rot));
    const CanvasViewRect& rect = app.canvasViews[view].rect;
    const double fit = 0.9
                     * std::min(static_cast<double>(rect.width) / ((width * c) + (height * s)),
                                static_cast<double>(rect.height) / ((width * s) + (height * c)));
    const float zoom = std::clamp(static_cast<float>(fit / windowState->dpiScale), app.zoomMin, app.zoomMax);
    Viewport fitted = viewport;
    fitted.posX = static_cast<double>(zone->x) + (width * 0.5);
    fitted.posY = static_cast<double>(zone->y) + (height * 0.5);
    fitted.zoomX = std::copysign(zoom, viewport.zoomX);
    fitted.zoomY = std::copysign(zoom, viewport.zoomY);
    if (app.navigate.mode == NavigateMode::None) {
        NavigationPush(view, viewport);
    }
    app.canvasViews[view].viewport = ViewportSnap(fitted, windowState->dpiScale);
    if (app.navigate.mode != NavigateMode::None) {
        NavigateBegin(app.navigate.view, app.navigate.mode);
    }
}

void AppExportZoneDelete(Window window, std::uint32_t zoneId) noexcept {
    ZoneScopedN("AppExportZoneDelete");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const bool wasModified = canvas->modified;
    if (std::erase_if(canvas->exportZones, [zoneId](const ExportZone& zone) { return zone.id == zoneId; }) > 0) {
        if (gAppState.exportZoneDrag.zoneId == zoneId) {
            gAppState.exportZoneDrag = {};
        }
        canvas->modified = true;
        CanvasEdited(canvas->id, wasModified);
    }
}

void AppExportZoneDuplicate(Window window, std::uint32_t zoneId) noexcept {
    ZoneScopedN("AppExportZoneDuplicate");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const ExportZone* source = ExportZoneFind(canvas->exportZones, zoneId);
    if (!source) {
        return;
    }
    ExportZone copy = *source;
    copy.id = canvas->nextExportZoneId++;
    copy.x += 64;
    copy.y += 64;
    copy.path.clear();
    copy.selected = true;
    for (ExportZone& zone : canvas->exportZones) {
        zone.selected = false;
    }
    const bool wasModified = canvas->modified;
    canvas->exportZones.push_back(std::move(copy));
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

// An export's background, premultiplied, from 0 to 255; all 0 for none.
[[nodiscard]] std::array<unsigned, 4> ExportUnder(const Color::Srgb& background) noexcept {
    const auto byte = [](float value) {
        return static_cast<unsigned>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    const float a = background.a;
    return {byte(background.r * a), byte(background.g * a), byte(background.b * a), byte(a)};
}

// A premultiplied pixel over `under`, as the view draws the canvas over its background.
void PixelOver(std::byte* pixel, const std::array<unsigned, 4>& under) noexcept {
    const unsigned rest = 255u - std::to_integer<unsigned>(pixel[3]);
    for (std::size_t channel = 0; channel < 4; ++channel) {
        pixel[channel] =
            static_cast<std::byte>(std::to_integer<unsigned>(pixel[channel]) + (((under[channel] * rest) + 127) / 255));
    }
}

// The export's image cropped to its pixels with any alpha, unless a selection's, the background put under it, then
// written; its errors shown in its window.
void ExportFinish() noexcept {
    ZoneScopedN("ExportFinish");
    ExportState& job = gAppState.exporting;
    PlatformImage image{.pixels = {}, .width = job.width, .height = job.height};
    std::uint32_t left = job.width;
    std::uint32_t top = job.height;
    std::uint32_t right = 0;
    std::uint32_t bottom = 0;
    for (std::uint32_t y = 0; y < job.height; ++y) {
        for (std::uint32_t x = 0; x < job.width; ++x) {
            if (job.pixels[(((std::size_t{y} * job.width) + x) * 4) + 3] != std::byte{0}) {
                left = std::min(left, x);
                top = std::min(top, y);
                right = std::max(right, x + 1);
                bottom = std::max(bottom, y + 1);
            }
        }
    }
    // A selection or export zone keeps its exact bounds; an image with nothing showing stays whole.
    if (!job.crop || job.masked || right == 0) {
        image.pixels = std::move(job.pixels);
    } else {
        image.width = right - left;
        image.height = bottom - top;
        image.pixels.resize(std::size_t{image.width} * image.height * 4);
        for (std::uint32_t y = 0; y < image.height; ++y) {
            std::memcpy(image.pixels.data() + (std::size_t{y} * image.width * 4),
                        job.pixels.data() + (((std::size_t{top + y} * job.width) + left) * 4),
                        std::size_t{image.width} * 4);
        }
    }
    // A selection's took its shape as it was copied.
    if (const std::array<unsigned, 4> under = ExportUnder(job.background); !job.masked && under[3] != 0) {
        for (std::size_t i = 0; i < image.pixels.size(); i += 4) {
            PixelOver(image.pixels.data() + i, under);
        }
    }
    image.ppi = job.ppi;
    const Window window = WindowGetState(job.window) ? job.window : kWindowInvalid;
    const std::filesystem::path path = job.path;
    job = {};
    if (const auto res = PlatformImageWrite(path, image); !res) {
        AppError(window, TextFormat(Text::ErrorExport, PathUtf8(path.filename()).c_str()), res.error());
    }
    ExportQueuePump();
}

// Each update, after TilesMarkVisible: the export's next positions whose root composite is current are copied, the
// others wanted, so the next submit composites them. Positions where nothing shows stay transparent.
void ExportUpdate() noexcept {
    ExportState& job = gAppState.exporting;
    if (job.canvas == kCanvasInvalid) {
        ExportQueuePump();
        if (job.canvas == kCanvasInvalid) {
            return;
        }
    }
    ZoneScopedN("ExportUpdate");
    CanvasState& canvas = gAppState.canvases[job.canvas];
    const Layer root = canvas.layersOrder.back();
    const std::array<unsigned, 4> under = ExportUnder(job.background);
    std::vector<TileKey> done;
    std::vector<TileKey> keys; // per position copied, the root's tile then, masked, the selection's
    std::vector<bool> shown;   // per position copied: false for one only the background covers
    for (std::size_t i = 0; i < job.remaining.size() && i < kExportWindow; ++i) {
        const TileKey gridPos = job.remaining[i];
        if (!FolderShowsTile(canvas, root, gridPos)) {
            done.push_back(gridPos);
            // A selection's background takes its shape here; without one, ExportFinish puts it under all.
            if (job.masked && under[3] != 0) {
                keys.push_back(TileGridPosLayerKey(gridPos, root));
                keys.push_back(TileGridPosLayerKey(gridPos, canvas.selection));
                shown.push_back(false);
            }
            continue;
        }
        const TileKey key = TileGridPosLayerKey(gridPos, root);
        if (const auto found = canvas.tileIndices.find(key); found != canvas.tileIndices.end()) {
            TileState& tile = canvas.tiles[found->second];
            tile.visibleFrame = gAppState.frame;
            TileAtlasCellMarkVisible(tile.cell);
            if (!HasAnyFlag(tile.flags, TileFlags::Dirty) && tile.cell != kTileAtlasCellInvalid
                && !std::ranges::contains(canvas.composites, key)) {
                done.push_back(gridPos);
                keys.push_back(key);
                if (job.masked) {
                    keys.push_back(TileGridPosLayerKey(gridPos, canvas.selection));
                }
                shown.push_back(true);
                continue;
            }
        }
        canvas.compositeWants.push_back(CompositeWant{.gridPos = gridPos, .level = 0});
    }
    if (!keys.empty()) {
        const std::size_t tileBytes = TileBytes(canvas.pixelFormat);
        std::vector<std::byte> pixels(keys.size() * tileBytes);
        if (const auto res = CanvasTilesGet(canvas, keys, pixels); !res) {
            const Window window = WindowGetState(job.window) ? job.window : kWindowInvalid;
            const std::string name = PathUtf8(job.path.filename());
            job = {};
            AppError(window, TextFormat(Text::ErrorExport, name.c_str()), res.error());
            ExportQueuePump();
            return;
        }
        constexpr std::int64_t kSize = kTileSize;
        const std::size_t stride = job.masked ? 2 : 1;
        for (std::size_t k = 0; k < keys.size(); k += stride) {
            std::byte* composite = pixels.data() + (k * tileBytes);
            const std::byte* mask = job.masked ? composite + tileBytes : nullptr;
            // A stale tile where nothing shows any more.
            if (!shown[k / stride]) {
                std::fill_n(composite, tileBytes, std::byte{0});
            }
            const TileGridPos pos = TileKeyGridPos(keys[k]);
            const std::int64_t tileX = std::int64_t{pos.x} * kSize;
            const std::int64_t tileY = std::int64_t{pos.y} * kSize;
            const std::int64_t endX = job.x + job.width;
            const std::int64_t endY = job.y + job.height;
            for (std::int64_t y = std::max(job.y, tileY); y < std::min(endY, tileY + kSize); ++y) {
                for (std::int64_t x = std::max(job.x, tileX); x < std::min(endX, tileX + kSize); ++x) {
                    const auto texel = static_cast<std::size_t>((((y - tileY) * kSize) + (x - tileX)) * 4);
                    std::byte* out = job.pixels.data() + ((((y - job.y) * job.width) + (x - job.x)) * 4);
                    std::copy_n(composite + texel, 4, out);
                    if (!mask) {
                        continue;
                    }
                    PixelOver(out, under);
                    const unsigned coverage = std::to_integer<unsigned>(mask[texel + 3]);
                    for (std::size_t channel = 0; channel < 4; ++channel) {
                        out[channel] =
                            static_cast<std::byte>(((std::to_integer<unsigned>(out[channel]) * coverage) + 127) / 255);
                    }
                }
            }
        }
    }
    std::erase_if(job.remaining, [&](TileKey gridPos) { return std::ranges::contains(done, gridPos); });
    if (job.remaining.empty()) {
        ExportFinish();
    }
}

// The benchmark's scene: kBenchmarkLayers layers, each crossed by kBenchmarkStrokes waves over a square of
// kBenchmarkSide canvas units around the origin; then kBenchmarkFrames of zooming in and panning across it.
constexpr std::uint32_t kBenchmarkLayers = 4;
constexpr std::uint32_t kBenchmarkStrokes = 24;
constexpr double kBenchmarkSide = 6144.0;
constexpr std::uint32_t kBenchmarkFrames = 240;
constexpr std::uint32_t kBenchmarkTransformFrames = 60;
constexpr std::uint32_t kBenchmarkColorAdjustFrames = 30;
// Updates in a row with nothing left to do before a phase counts as done.
constexpr std::uint32_t kBenchmarkSettleUpdates = 3;

[[nodiscard]] double MillisecondsSince(std::chrono::steady_clock::time_point start) noexcept {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void BenchmarkTracyMessage(std::string_view text) noexcept {
#if defined(TRACY_ENABLE)
    TracyMessage(text.data(), text.size());
#else
    (void)text;
#endif
}

void BenchmarkRecord(std::string_view name, double milliseconds) noexcept {
    gAppState.benchmark.results.push_back(BenchmarkResult{.name = name, .milliseconds = milliseconds});
    const std::string msg = std::format("benchmark end: {} ({:.1f} ms)", name, milliseconds);
    BenchmarkTracyMessage(msg);
    MIDORI_LOG_INFO("benchmark: {} {:.1f} ms", name, milliseconds);
}

// What the phase started is done: no stroke, export or work of the app's for kBenchmarkSettleUpdates updates.
[[nodiscard]] bool BenchmarkSettled() noexcept {
    AppState& app = gAppState;
    const bool idle = !app.busy && app.stroke.canvas == kCanvasInvalid && app.exporting.canvas == kCanvasInvalid
                   && app.exportQueue.empty();
    app.benchmark.idleUpdates = idle ? app.benchmark.idleUpdates + 1 : 0;
    return app.benchmark.idleUpdates >= kBenchmarkSettleUpdates;
}

// The whole scene in the view, at a zoom from it to 400% by `t` from 0 to 1, circling in toward the center and turning.
[[nodiscard]] Viewport BenchmarkViewport(const CanvasViewState& view, float dpiScale, double t) noexcept {
    const double side = std::min(view.rect.width, view.rect.height) / static_cast<double>(dpiScale);
    const double fit = std::max(side, 1.0) / kBenchmarkSide;
    const double radius = kBenchmarkSide * 0.3 * (1.0 - t);
    const double angle = t * 4.0 * std::numbers::pi;
    return Viewport{
        .posX = std::cos(angle) * radius,
        .posY = std::sin(angle) * radius,
        .zoomX = static_cast<float>(fit * std::pow(4.0 / fit, t)),
        .zoomY = static_cast<float>(fit * std::pow(4.0 / fit, t)),
        .rot = static_cast<float>(t * std::numbers::pi / 6.0),
    };
}

// Stroke `index`: a wave across the scene on the layer it falls to, in that layer's hue, with the built-in brush at
// size 48.
void BenchmarkStroke(std::uint32_t index) noexcept {
    const BenchmarkState& bench = gAppState.benchmark;
    CanvasState& canvas = gAppState.canvases[bench.canvas];
    const std::uint32_t layer = index / kBenchmarkStrokes;
    // Bottom first; the root is last.
    canvas.activeLayer = canvas.layersOrder[layer];
    const MdslBrush& source = gAppState.tools.shaders[0].brush;
    BrushState brush{};
    BrushParamsDefault(brush, source);
    if (const int size = BrushParamFind(source.params, "size"); size >= 0) {
        brush.params[static_cast<std::size_t>(size)].value[0] = 48.0f;
    }
    const double half = kBenchmarkSide * 0.5;
    const double row =
        ((static_cast<double>(index % kBenchmarkStrokes) + 0.5) / kBenchmarkStrokes * kBenchmarkSide) - half;
    const double hue = 2.0 * std::numbers::pi * static_cast<double>(layer) / kBenchmarkLayers;
    const auto channel = [hue](double offset) {
        return static_cast<float>(0.5 + (0.5 * std::cos(hue + offset)));
    };
    const auto point = [&](double x) {
        return StrokePoint{
            .x = x,
            .y = row + (std::sin((x / 300.0) + static_cast<double>(layer)) * 120.0),
            .time = (x + half) / kBenchmarkSide,
            .pressure = 0.8f,
            .tiltX = 0.0f,
            .tiltY = 0.0f,
        };
    };
    StrokeBegin(StrokeBeginInfo{
        .brush = brush,
        .color = Color::Srgb{.r = channel(0.0), .g = channel(2.1), .b = channel(4.2), .a = 1.0f},
        .point = point(-half),
        .layer = canvas.activeLayer,
        .view = bench.view,
        .mode = StrokeMode::Paint,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::Brush,
        .shader = 0,
    });
    for (double x = -half + 8.0; x <= half; x += 8.0) {
        StrokeTo(point(x));
    }
    StrokeEnd();
}

constexpr auto kBenchmarkWatchdog = std::chrono::seconds(30);

void BenchmarkSetStatus(float progress, std::string text) noexcept {
    BenchmarkState& bench = gAppState.benchmark;
    bench.progress = std::clamp(progress, 0.0f, 1.0f);
    bench.status = std::move(text);
}

void BenchmarkTouchProgress() noexcept {
    gAppState.benchmark.lastProgress = std::chrono::steady_clock::now();
}

// Logs and displays which subsystem is still busy when the watchdog fires.
void BenchmarkLogStuckReason() noexcept {
    const AppState& app = gAppState;
    const StrokeState& stroke = app.stroke;
    const bool shaderPending = std::ranges::any_of(
        app.tools.shaders, [](const ToolShader& shader) { return shader.compiling || shader.ready; });
    const bool uploadPending =
        std::ranges::any_of(app.transfers.uploads, [](const TileSlot& slot) { return slot.state != TileSlotState::Free; });
    const bool downloadPending =
        std::ranges::any_of(app.transfers.downloads, [](const TileSlot& slot) { return slot.state != TileSlotState::Free; });
    std::string reasons;
    const auto add = [&](std::string_view label, bool cond) {
        if (cond) {
            if (!reasons.empty()) {
                reasons += ", ";
            }
            reasons += label;
        }
    };
    add("app.busy", app.busy);
    add("stroke", stroke.canvas != kCanvasInvalid);
    add("stroke.ended", stroke.canvas != kCanvasInvalid && stroke.ended);
    add("transformDirty", stroke.canvas != kCanvasInvalid && stroke.transformDirty);
    add("atlasPending", GraphicsTileAtlasPending());
    add("selAtlasPending", GraphicsSelectionAtlasPending());
    add("exporting", app.exporting.canvas != kCanvasInvalid);
    add("exportQueue", !app.exportQueue.empty());
    add("historyPool.ops", !app.historyPool.ops.empty());
    add("shaderPending", shaderPending);
    add("uploadPending", uploadPending);
    add("downloadPending", downloadPending);
    if (app.benchmark.canvas != kCanvasInvalid) {
        const CanvasState& canvas = app.canvases[app.benchmark.canvas];
        add("canvas.history.pending", canvas.history.pending != 0);
        add("canvas.merge", canvas.merge.result != kLayerInvalid);
        add("canvas.creates", !canvas.creates.empty());
        add("canvas.mipBuilds", !canvas.mipBuilds.empty());
        add("canvas.composites", !canvas.composites.empty());
    }
    if (reasons.empty()) {
        reasons = "unknown";
    }
    if (app.exporting.canvas != kCanvasInvalid) {
        const ExportState& exp = app.exporting;
        const CanvasState& expCanvas = app.canvases[exp.canvas];
        std::string extra =
            std::format(" ({}x{}, masked={}, remaining={}", exp.width, exp.height, exp.masked, exp.remaining.size());
        if (!exp.remaining.empty() && !expCanvas.layersOrder.empty()) {
            const Layer root = expCanvas.layersOrder.back();
            const TileKey key = TileGridPosLayerKey(exp.remaining.front(), root);
            if (const auto found = expCanvas.tileIndices.find(key); found != expCanvas.tileIndices.end()) {
                const TileState& tile = expCanvas.tiles[found->second];
                extra += std::format(", first=dirty:{}/cell:{}/inComp:{}",
                                     HasAnyFlag(tile.flags, TileFlags::Dirty),
                                     tile.cell != kTileAtlasCellInvalid,
                                     std::ranges::contains(expCanvas.composites, key));
            } else {
                extra += ", first=missing";
            }
        }
        extra += ")";
        MIDORI_LOG_ERROR("benchmark: export state{}", extra);
    }
    MIDORI_LOG_ERROR("benchmark: timed out in '{}' (waiting on: {})", app.benchmark.status, reasons);
    {
        int uJob = 0, uReady = 0, uRec = 0, uGpu = 0;
        for (TileTransferSlot i = 0; i < app.transfers.count; ++i) {
            switch (app.transfers.uploads[i].state) {
                case TileSlotState::Job:    ++uJob; break;
                case TileSlotState::Ready:  ++uReady; break;
                case TileSlotState::Record: ++uRec; break;
                case TileSlotState::Gpu:    ++uGpu; break;
                case TileSlotState::Free:   break;
            }
        }
        const std::size_t compWants = app.benchmark.canvas != kCanvasInvalid
                                        ? app.canvases[app.benchmark.canvas].compositeWants.size()
                                        : 0;
        const std::size_t loadWants = app.benchmark.canvas != kCanvasInvalid
                                        ? app.canvases[app.benchmark.canvas].compositeLoadWants.size()
                                        : 0;
        MIDORI_LOG_ERROR(
            "benchmark: diag uploads(job={}, ready={}, rec={}, gpu={}) atlas({}/{}) sel({}/{}) compWants={} loadWants={}",
            uJob, uReady, uRec, uGpu, app.atlas.count, app.atlas.limit, app.selectionAtlas.count,
            app.selectionAtlas.limit, compWants, loadWants);
    }
    gAppState.benchmark.status = std::format("Timed out waiting on: {}", reasons);
}

// Runs a rectangular selection stroke on the benchmark canvas.
void BenchmarkSelectRect(double minX, double minY, double maxX, double maxY, StrokeMode mode) noexcept {
    ZoneScopedN("BenchmarkSelectRect");
    const BenchmarkState& bench = gAppState.benchmark;
    CanvasState& canvas = gAppState.canvases[bench.canvas];
    const Layer layer = LayerSelectionTake(canvas);
    if (layer == kLayerInvalid) {
        return;
    }
    StrokeBegin(StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = {.x = minX, .y = minY, .pressure = 1.0f},
        .layer = layer,
        .view = bench.view,
        .mode = mode,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::Rect,
    });
    StrokeTo(StrokePoint{.x = maxX, .y = maxY, .time = 1.0, .pressure = 1.0f});
    SelectionBoundsFollow();
    StrokeEnd();
}

// Runs a deterministic star-shaped lasso selection stroke on the benchmark canvas.
void BenchmarkSelectLasso(double cx, double cy, double outerRadius, double innerRadius, std::uint32_t vertices,
                          StrokeMode mode) noexcept {
    ZoneScopedN("BenchmarkSelectLasso");
    const BenchmarkState& bench = gAppState.benchmark;
    CanvasState& canvas = gAppState.canvases[bench.canvas];
    const Layer layer = LayerSelectionTake(canvas);
    if (layer == kLayerInvalid) {
        return;
    }
    const auto vertexAt = [&](std::uint32_t i) {
        const double angle = (2.0 * std::numbers::pi * static_cast<double>(i)) / static_cast<double>(vertices);
        const double radius = (i % 2 == 0) ? outerRadius : innerRadius;
        return StrokePoint{
            .x = cx + (std::cos(angle) * radius),
            .y = cy + (std::sin(angle) * radius),
            .time = static_cast<double>(i) / static_cast<double>(vertices),
            .pressure = 1.0f,
        };
    };
    StrokeBegin(StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = vertexAt(0),
        .layer = layer,
        .view = bench.view,
        .mode = mode,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::Lasso,
    });
    for (std::uint32_t i = 1; i < vertices; ++i) {
        StrokeTo(vertexAt(i));
    }
    SelectionBoundsFollow();
    StrokeEnd();
}

enum BenchmarkSelectionStep : std::uint32_t {
    kBenchSelRectCreate = 0,
    kBenchSelLassoCreate,
    kBenchSelAdd,
    kBenchSelSubtract,
    kBenchSelIntersect,
    kBenchSelExclude,
    kBenchSelTransform,
    kBenchSelColorAdjust,
    kBenchSelLevels,
    kBenchSelDelete,
    kBenchSelClear,
    kBenchSelDone,
};

[[nodiscard]] std::string_view BenchmarkSelectionLabel(std::uint32_t step) noexcept {
    switch (step) {
        case kBenchSelRectCreate:  return "selection rect create";
        case kBenchSelLassoCreate: return "selection lasso create";
        case kBenchSelAdd:         return "selection add";
        case kBenchSelSubtract:    return "selection subtract";
        case kBenchSelIntersect:   return "selection intersect";
        case kBenchSelExclude:     return "selection exclude";
        case kBenchSelTransform:   return "selection transform";
        case kBenchSelColorAdjust: return "selection colorAdjust";
        case kBenchSelLevels:      return "selection levels";
        case kBenchSelDelete:      return "selection delete";
        case kBenchSelClear:       return "selection clear";
        default:                   return "selection";
    }
}

[[nodiscard]] float BenchmarkSelectionProgress(std::uint32_t step, float sub = 0.0f) noexcept {
    const float frac = (static_cast<float>(step) + std::clamp(sub, 0.0f, 1.0f)) / static_cast<float>(kBenchSelDone);
    return 0.45f + (0.20f * frac);
}

// Drives all selection sub-steps deterministically. Returns true when every sub-step has settled.
[[nodiscard]] bool BenchmarkSelectionUpdate() noexcept {
    ZoneScopedN("BenchmarkSelectionUpdate");
    AppState& app = gAppState;
    BenchmarkState& bench = app.benchmark;
    CanvasState& canvas = app.canvases[bench.canvas];

    if (LayerSelectionTake(canvas) == kLayerInvalid) {
        MIDORI_LOG_WARN("benchmark: could not allocate selection layer; skipping selection phase");
        return true;
    }

    // Multi-frame interactive sub-steps.
    if (bench.selectionSubActive && bench.selectionStep == kBenchSelTransform) {
        const auto now = std::chrono::steady_clock::now();
        bench.frameMax =
            std::max(bench.frameMax, std::chrono::duration<double, std::milli>(now - bench.frameTime).count());
        bench.frameTime = now;
        if (bench.step < kBenchmarkTransformFrames && AppTransforming()) {
            const double t = static_cast<double>(bench.step++) / static_cast<double>(kBenchmarkTransformFrames - 1);
            const TransformParams params{
                .offsetX = std::sin(t * 2.0 * std::numbers::pi) * 256.0,
                .offsetY = std::cos(t * 2.0 * std::numbers::pi) * 192.0,
                .scaleX = 1.0 + (0.25 * std::sin(t * std::numbers::pi)),
                .scaleY = 1.0 - (0.15 * std::sin(t * std::numbers::pi)),
                .rotation = t * (std::numbers::pi / 8.0),
            };
            StrokeTransformTo(TransformMatrix(params, app.stroke.selectionBefore));
            canvas.selectionBounds = StrokeTransformBounds(app.stroke.transform, app.stroke.selectionBefore);
            BenchmarkSetStatus(
                BenchmarkSelectionProgress(bench.selectionStep,
                                           static_cast<float>(bench.step) / static_cast<float>(kBenchmarkTransformFrames)),
                std::format("Selection: Transform ({}/{})", bench.step, kBenchmarkTransformFrames));
            BenchmarkTouchProgress();
            return false;
        }
        AppTransformEnd(true);
        bench.selectionSubActive = false;
        bench.idleUpdates = 0;
        BenchmarkRecord("selection transform", MillisecondsSince(bench.phaseStart));
        BenchmarkRecord("selection transform slowest frame", bench.frameMax);
        ++bench.selectionStep;
        BenchmarkTouchProgress();
        return false;
    }

    if (bench.selectionSubActive && bench.selectionStep == kBenchSelColorAdjust) {
        if (bench.step < kBenchmarkColorAdjustFrames && AppColorAdjusting()) {
            const double t = static_cast<double>(bench.step++) / static_cast<double>(kBenchmarkColorAdjustFrames - 1);
            StrokeColorAdjustTo(ColorAdjustParams{
                .hue = static_cast<float>((t - 0.5) * 180.0),
                .saturation = static_cast<float>(0.35 * std::sin(t * std::numbers::pi)),
                .lightness = 0.0f,
                .contrast = static_cast<float>(0.25 * std::sin(t * std::numbers::pi)),
                .mode = ColorAdjustMode::ColorTweak,
            });
            BenchmarkSetStatus(
                BenchmarkSelectionProgress(
                    bench.selectionStep, static_cast<float>(bench.step) / static_cast<float>(kBenchmarkColorAdjustFrames)),
                std::format("Selection: Color adjust ({}/{})", bench.step, kBenchmarkColorAdjustFrames));
            BenchmarkTouchProgress();
            return false;
        }
        AppColorAdjustEnd(true);
        bench.selectionSubActive = false;
        bench.idleUpdates = 0;
        BenchmarkRecord("selection colorAdjust", MillisecondsSince(bench.phaseStart));
        ++bench.selectionStep;
        BenchmarkTouchProgress();
        return false;
    }

    if (bench.selectionSubActive && bench.selectionStep == kBenchSelLevels) {
        if (bench.step < kBenchmarkColorAdjustFrames && AppColorAdjusting()) {
            const double t = static_cast<double>(bench.step++) / static_cast<double>(kBenchmarkColorAdjustFrames - 1);
            Curve curve{};
            curve.count = 3;
            curve.points[0] = {.x = 0.0f, .y = 0.0f};
            curve.points[1] = {.x = 0.5f, .y = static_cast<float>(0.35 + (0.3 * t))};
            curve.points[2] = {.x = 1.0f, .y = 1.0f};
            StrokeColorAdjustTo(ColorAdjustParams{
                .curve = curve,
                .mode = ColorAdjustMode::Levels,
                .channels = kColorChannelsRgb,
            });
            BenchmarkSetStatus(
                BenchmarkSelectionProgress(
                    bench.selectionStep, static_cast<float>(bench.step) / static_cast<float>(kBenchmarkColorAdjustFrames)),
                std::format("Selection: Levels ({}/{})", bench.step, kBenchmarkColorAdjustFrames));
            BenchmarkTouchProgress();
            return false;
        }
        AppColorAdjustEnd(true);
        bench.selectionSubActive = false;
        bench.idleUpdates = 0;
        BenchmarkRecord("selection levels", MillisecondsSince(bench.phaseStart));
        ++bench.selectionStep;
        BenchmarkTouchProgress();
        return false;
    }

    if (!BenchmarkSettled()) {
        return false;
    }

    if (bench.selectionSubActive) {
        BenchmarkRecord(BenchmarkSelectionLabel(bench.selectionStep), MillisecondsSince(bench.phaseStart));
        bench.selectionSubActive = false;
        ++bench.selectionStep;
        BenchmarkTouchProgress();
    }

    if (bench.selectionStep >= kBenchSelDone) {
        return true;
    }

    if (const auto windowState = WindowGetState(bench.window)) {
        app.canvasViews[bench.view].viewport =
            ViewportSnap(BenchmarkViewport(app.canvasViews[bench.view], windowState->dpiScale, 0.25),
                         windowState->dpiScale);
    }
    canvas.activeLayer = canvas.layersOrder[0];
    bench.phaseStart = std::chrono::steady_clock::now();
    bench.idleUpdates = 0;
    bench.selectionSubActive = true;
    BenchmarkTouchProgress();
    BenchmarkSetStatus(BenchmarkSelectionProgress(bench.selectionStep),
                       std::format("Selection ({}/{}): {}", bench.selectionStep + 1,
                                   static_cast<std::uint32_t>(kBenchSelDone),
                                   BenchmarkSelectionLabel(bench.selectionStep)));

    switch (bench.selectionStep) {
        case kBenchSelRectCreate: {
            ZoneScopedN("benchmark.selection.rect");
            BenchmarkTracyMessage("benchmark start: selection.rect");
            BenchmarkSelectRect(-1024.0, -1024.0, 1024.0, 1024.0, StrokeMode::Replace);
            break;
        }
        case kBenchSelLassoCreate: {
            ZoneScopedN("benchmark.selection.lasso");
            BenchmarkTracyMessage("benchmark start: selection.lasso");
            BenchmarkSelectLasso(0.0, 0.0, 1100.0, 550.0, 64, StrokeMode::Replace);
            break;
        }
        case kBenchSelAdd: {
            ZoneScopedN("benchmark.selection.add");
            BenchmarkTracyMessage("benchmark start: selection.add");
            BenchmarkSelectRect(-1152.0, -384.0, 1152.0, 384.0, StrokeMode::Paint);
            break;
        }
        case kBenchSelSubtract: {
            ZoneScopedN("benchmark.selection.subtract");
            BenchmarkTracyMessage("benchmark start: selection.subtract");
            BenchmarkSelectRect(-256.0, -256.0, 256.0, 256.0, StrokeMode::Erase);
            break;
        }
        case kBenchSelIntersect: {
            ZoneScopedN("benchmark.selection.intersect");
            BenchmarkTracyMessage("benchmark start: selection.intersect");
            BenchmarkSelectRect(-896.0, -896.0, 896.0, 896.0, StrokeMode::Intersect);
            break;
        }
        case kBenchSelExclude: {
            ZoneScopedN("benchmark.selection.exclude");
            BenchmarkTracyMessage("benchmark start: selection.exclude");
            BenchmarkSelectRect(-512.0, -512.0, 512.0, 512.0, StrokeMode::Exclude);
            break;
        }
        case kBenchSelTransform: {
            ZoneScopedN("benchmark.selection.transform");
            BenchmarkTracyMessage("benchmark start: selection.transform");
            bench.step = 0;
            bench.frameMax = 0.0;
            bench.frameTime = bench.phaseStart;
            if (SelectionEmpty(canvas.selectionBounds)
                || ActionBlocked(bench.window, ActionId::SelectionTransform, 0) != Text::Count_) {
                MIDORI_LOG_WARN("benchmark: selection transform skipped (empty or blocked)");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            } else if (const auto res = AppTransformMode(bench.window); !res || !AppTransforming()) {
                MIDORI_LOG_WARN("benchmark: selection transform failed to start");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            }
            break;
        }
        case kBenchSelColorAdjust: {
            ZoneScopedN("benchmark.selection.colorAdjust");
            BenchmarkTracyMessage("benchmark start: selection.colorAdjust");
            bench.step = 0;
            if (SelectionEmpty(canvas.selectionBounds)
                || ActionBlocked(bench.window, ActionId::SelectionColorAdjust, 0) != Text::Count_) {
                MIDORI_LOG_WARN("benchmark: selection colorAdjust skipped (empty or blocked)");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            } else if (const auto res = AppColorAdjustMode(bench.window, ColorAdjustMode::ColorTweak);
                       !res || !AppColorAdjusting()) {
                MIDORI_LOG_WARN("benchmark: selection colorAdjust failed to start");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            }
            break;
        }
        case kBenchSelLevels: {
            ZoneScopedN("benchmark.selection.levels");
            BenchmarkTracyMessage("benchmark start: selection.levels");
            bench.step = 0;
            if (SelectionEmpty(canvas.selectionBounds)
                || ActionBlocked(bench.window, ActionId::SelectionLevels, 0) != Text::Count_) {
                MIDORI_LOG_WARN("benchmark: selection levels skipped (empty or blocked)");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            } else if (const auto res = AppColorAdjustMode(bench.window, ColorAdjustMode::Levels);
                       !res || !AppColorAdjusting()) {
                MIDORI_LOG_WARN("benchmark: selection levels failed to start");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            }
            break;
        }
        case kBenchSelDelete: {
            ZoneScopedN("benchmark.selection.delete");
            BenchmarkTracyMessage("benchmark start: selection.delete");
            if (SelectionEmpty(canvas.selectionBounds)) {
                MIDORI_LOG_WARN("benchmark: selection delete skipped (empty)");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            } else {
                SelectionDelete(bench.window);
            }
            break;
        }
        case kBenchSelClear: {
            ZoneScopedN("benchmark.selection.clear");
            BenchmarkTracyMessage("benchmark start: selection.clear");
            if (SelectionEmpty(canvas.selectionBounds)) {
                MIDORI_LOG_WARN("benchmark: selection clear skipped (empty)");
                bench.selectionSubActive = false;
                ++bench.selectionStep;
            } else {
                SelectionClear(bench.window);
            }
            break;
        }
        default:
            break;
    }
    return false;
}

constexpr std::uint32_t kBenchmarkOpacityFrames = 30;
constexpr std::uint32_t kBenchmarkHistorySteps = 3;

enum BenchmarkLayerStep : std::uint32_t {
    kBenchLayerNew = 0,
    kBenchLayerNewFolder,
    kBenchLayerOpacity,
    kBenchLayerBlend,
    kBenchLayerHide,
    kBenchLayerShow,
    kBenchLayerLock,
    kBenchLayerUnlock,
    kBenchLayerMove,
    kBenchLayerMerge,
    kBenchLayerDelete,
    kBenchLayerDone,
};

[[nodiscard]] std::string_view BenchmarkLayerLabel(std::uint32_t step) noexcept {
    switch (step) {
        case kBenchLayerNew:       return "layer new";
        case kBenchLayerNewFolder: return "layer new folder";
        case kBenchLayerOpacity:   return "layer opacity";
        case kBenchLayerBlend:     return "layer blend";
        case kBenchLayerHide:      return "layer hide";
        case kBenchLayerShow:      return "layer show";
        case kBenchLayerLock:      return "layer lock";
        case kBenchLayerUnlock:    return "layer unlock";
        case kBenchLayerMove:      return "layer move";
        case kBenchLayerMerge:     return "layer merge";
        case kBenchLayerDelete:    return "layer delete";
        default:                   return "layer";
    }
}

[[nodiscard]] float BenchmarkLayerProgress(std::uint32_t step, float sub = 0.0f) noexcept {
    const float frac = (static_cast<float>(step) + std::clamp(sub, 0.0f, 1.0f)) / static_cast<float>(kBenchLayerDone);
    return 0.65f + (0.13f * frac);
}

[[nodiscard]] bool BenchmarkLayersUpdate() noexcept {
    ZoneScopedN("BenchmarkLayersUpdate");
    AppState& app = gAppState;
    BenchmarkState& bench = app.benchmark;
    CanvasState& canvas = app.canvases[bench.canvas];

    if (bench.subActive && bench.subStep == kBenchLayerOpacity) {
        if (bench.step < kBenchmarkOpacityFrames && !canvas.layersOrder.empty()) {
            const Layer target = canvas.layersOrder[0];
            LayerProperties props = LayerPropertiesGet(canvas, target);
            const float t = static_cast<float>(bench.step++) / static_cast<float>(kBenchmarkOpacityFrames - 1);
            props.opacity = 0.2f + (0.8f * std::abs(std::sin(t * std::numbers::pi_v<float>)));
            (void)LayerPropertiesSet(bench.canvas, target, props);
            BenchmarkSetStatus(
                BenchmarkLayerProgress(bench.subStep,
                                       static_cast<float>(bench.step) / static_cast<float>(kBenchmarkOpacityFrames)),
                std::format("Layers: Opacity ({}/{})", bench.step, kBenchmarkOpacityFrames));
            BenchmarkTouchProgress();
            return false;
        }
        if (!canvas.layersOrder.empty()) {
            const Layer target = canvas.layersOrder[0];
            LayerProperties before = LayerPropertiesGet(canvas, target);
            before.opacity = 1.0f;
            LayerProperties props = before;
            props.opacity = 1.0f;
            (void)LayerPropertiesSet(bench.canvas, target, props);
            LayerPropertiesCommit(bench.canvas, std::span(&target, 1), std::span(&before, 1));
        }
        bench.subActive = false;
        bench.idleUpdates = 0;
        BenchmarkRecord("layer opacity", MillisecondsSince(bench.phaseStart));
        ++bench.subStep;
        BenchmarkTouchProgress();
        return false;
    }

    if (!BenchmarkSettled()) {
        return false;
    }

    if (bench.subActive) {
        BenchmarkRecord(BenchmarkLayerLabel(bench.subStep), MillisecondsSince(bench.phaseStart));
        bench.subActive = false;
        ++bench.subStep;
        BenchmarkTouchProgress();
    }

    if (bench.subStep >= kBenchLayerDone) {
        return true;
    }

    bench.phaseStart = std::chrono::steady_clock::now();
    bench.idleUpdates = 0;
    bench.subActive = true;
    BenchmarkTouchProgress();
    BenchmarkSetStatus(BenchmarkLayerProgress(bench.subStep),
                       std::format("Layers ({}/{}): {}", bench.subStep + 1,
                                   static_cast<std::uint32_t>(kBenchLayerDone), BenchmarkLayerLabel(bench.subStep)));

    switch (bench.subStep) {
        case kBenchLayerNew: {
            ZoneScopedN("benchmark.layer.new");
            BenchmarkTracyMessage("benchmark start: layer.new");
            AppLayerNew(bench.window, false);
            break;
        }
        case kBenchLayerNewFolder: {
            ZoneScopedN("benchmark.layer.newFolder");
            BenchmarkTracyMessage("benchmark start: layer.newFolder");
            AppLayerNew(bench.window, true);
            break;
        }
        case kBenchLayerOpacity: {
            ZoneScopedN("benchmark.layer.opacity");
            BenchmarkTracyMessage("benchmark start: layer.opacity");
            bench.step = 0;
            break;
        }
        case kBenchLayerBlend: {
            ZoneScopedN("benchmark.layer.blend");
            BenchmarkTracyMessage("benchmark start: layer.blend");
            if (!canvas.layersOrder.empty()) {
                canvas.activeLayer = canvas.layersOrder[0];
                AppLayerBlendModeCycle(bench.window, true);
                AppLayerBlendModeCycle(bench.window, false);
            }
            break;
        }
        case kBenchLayerHide: {
            ZoneScopedN("benchmark.layer.hide");
            BenchmarkTracyMessage("benchmark start: layer.hide");
            if (!canvas.layersOrder.empty()) {
                canvas.activeLayer = canvas.layersOrder[0];
                AppLayerToggleHidden(bench.window);
            }
            break;
        }
        case kBenchLayerShow: {
            ZoneScopedN("benchmark.layer.show");
            BenchmarkTracyMessage("benchmark start: layer.show");
            if (!canvas.layersOrder.empty()) {
                canvas.activeLayer = canvas.layersOrder[0];
                AppLayerToggleHidden(bench.window);
            }
            break;
        }
        case kBenchLayerLock: {
            ZoneScopedN("benchmark.layer.lock");
            BenchmarkTracyMessage("benchmark start: layer.lock");
            if (!canvas.layersOrder.empty()) {
                canvas.activeLayer = canvas.layersOrder[0];
                AppLayerToggleLocked(bench.window);
            }
            break;
        }
        case kBenchLayerUnlock: {
            ZoneScopedN("benchmark.layer.unlock");
            BenchmarkTracyMessage("benchmark start: layer.unlock");
            if (!canvas.layersOrder.empty()) {
                canvas.activeLayer = canvas.layersOrder[0];
                AppLayerToggleLocked(bench.window);
            }
            break;
        }
        case kBenchLayerMove: {
            ZoneScopedN("benchmark.layer.move");
            BenchmarkTracyMessage("benchmark start: layer.move");
            if (canvas.layersOrder.size() >= 2) {
                canvas.activeLayer = canvas.layersOrder[0];
                AppLayerMove(bench.window, true);
                AppLayerMove(bench.window, false);
            }
            break;
        }
        case kBenchLayerMerge: {
            ZoneScopedN("benchmark.layer.merge");
            BenchmarkTracyMessage("benchmark start: layer.merge");
            if (canvas.layersOrder.size() >= 2) {
                // Merge one of the painted layers down (skipping empty layers we just added).
                canvas.activeLayer = canvas.layersOrder[1];
                AppLayerMerge(bench.window);
            }
            break;
        }
        case kBenchLayerDelete: {
            ZoneScopedN("benchmark.layer.delete");
            BenchmarkTracyMessage("benchmark start: layer.delete");
            if (canvas.layersOrder.size() >= 2) {
                canvas.activeLayer = canvas.layersOrder.back();
                AppLayerDelete(bench.window);
            }
            break;
        }
        default:
            break;
    }
    return false;
}

[[nodiscard]] bool BenchmarkHistoryUpdate() noexcept {
    ZoneScopedN("BenchmarkHistoryUpdate");
    BenchmarkState& bench = gAppState.benchmark;
    if (!BenchmarkSettled()) {
        return false;
    }
    // subStep: 0..kBenchmarkHistorySteps-1 = undo, kBenchmarkHistorySteps..2*kBenchmarkHistorySteps-1 = redo
    if (bench.subActive) {
        ++bench.step;
        BenchmarkTouchProgress();
        if (bench.subStep == 0 && bench.step >= kBenchmarkHistorySteps) {
            BenchmarkRecord("history undo", MillisecondsSince(bench.phaseStart));
            bench.subStep = 1;
            bench.step = 0;
            bench.subActive = false;
            return false;
        }
        if (bench.subStep == 1 && bench.step >= kBenchmarkHistorySteps) {
            BenchmarkRecord("history redo", MillisecondsSince(bench.phaseStart));
            bench.subActive = false;
            return true;
        }
    }

    if (!bench.subActive) {
        bench.phaseStart = std::chrono::steady_clock::now();
        bench.step = 0;
        bench.subActive = true;
    }
    bench.idleUpdates = 0;
    BenchmarkTouchProgress();
    if (bench.subStep == 0) {
        ZoneScopedN("benchmark.history.undo");
        if (bench.step == 0) {
            BenchmarkTracyMessage("benchmark start: history.undo");
        }
        BenchmarkSetStatus(0.78f + (0.035f * (static_cast<float>(bench.step + 1) / static_cast<float>(kBenchmarkHistorySteps))),
                           std::format("History: Undo ({}/{})", bench.step + 1, kBenchmarkHistorySteps));
        (void)AppUndo(bench.window);
    } else {
        ZoneScopedN("benchmark.history.redo");
        if (bench.step == 0) {
            BenchmarkTracyMessage("benchmark start: history.redo");
        }
        BenchmarkSetStatus(0.815f + (0.035f * (static_cast<float>(bench.step + 1) / static_cast<float>(kBenchmarkHistorySteps))),
                           std::format("History: Redo ({}/{})", bench.step + 1, kBenchmarkHistorySteps));
        (void)AppRedo(bench.window);
    }
    return false;
}

enum BenchmarkEditStep : std::uint32_t {
    kBenchEditSelect = 0,
    kBenchEditCopy,
    kBenchEditCut,
    kBenchEditPaste,
    kBenchEditClear,
    kBenchEditDone,
};

[[nodiscard]] bool BenchmarkEditUpdate() noexcept {
    ZoneScopedN("BenchmarkEditUpdate");
    BenchmarkState& bench = gAppState.benchmark;
    CanvasState& canvas = gAppState.canvases[bench.canvas];
    if (bench.subActive && bench.subStep == kBenchEditPaste && AppTransforming()) {
        AppTransformEnd(true);
        return false;
    }
    if (!BenchmarkSettled()) {
        return false;
    }

    if (bench.subActive) {
        const std::string_view label = [&]() -> std::string_view {
            switch (bench.subStep) {
                case kBenchEditCopy:  return "edit copy";
                case kBenchEditCut:   return "edit cut";
                case kBenchEditPaste: return "edit paste";
                default:              return "";
            }
        }();
        if (!label.empty()) {
            BenchmarkRecord(label, MillisecondsSince(bench.phaseStart));
        }
        bench.subActive = false;
        ++bench.subStep;
        BenchmarkTouchProgress();
    }

    if (bench.subStep >= kBenchEditDone) {
        return true;
    }

    if (!canvas.layersOrder.empty()) {
        canvas.activeLayer = canvas.layersOrder[0];
    }
    bench.phaseStart = std::chrono::steady_clock::now();
    bench.idleUpdates = 0;
    bench.subActive = true;
    BenchmarkTouchProgress();
    const float frac = static_cast<float>(bench.subStep) / static_cast<float>(kBenchEditDone);
    BenchmarkSetStatus(0.85f + (0.05f * frac),
                       std::format("Edit ({}/{})", bench.subStep + 1, static_cast<std::uint32_t>(kBenchEditDone)));

    switch (bench.subStep) {
        case kBenchEditSelect: {
            ZoneScopedN("benchmark.edit.select");
            BenchmarkTracyMessage("benchmark start: edit.select");
            BenchmarkSelectRect(-768.0, -768.0, 768.0, 768.0, StrokeMode::Replace);
            break;
        }
        case kBenchEditCopy: {
            ZoneScopedN("benchmark.edit.copy");
            BenchmarkTracyMessage("benchmark start: edit.copy");
            if (!SelectionEmpty(canvas.selectionBounds)) {
                AppCopy(bench.window, false);
            }
            break;
        }
        case kBenchEditCut: {
            ZoneScopedN("benchmark.edit.cut");
            BenchmarkTracyMessage("benchmark start: edit.cut");
            if (!SelectionEmpty(canvas.selectionBounds)) {
                AppCopy(bench.window, true);
            }
            break;
        }
        case kBenchEditPaste: {
            ZoneScopedN("benchmark.edit.paste");
            BenchmarkTracyMessage("benchmark start: edit.paste");
            AppPaste(bench.window);
            break;
        }
        case kBenchEditClear: {
            ZoneScopedN("benchmark.edit.clear");
            BenchmarkTracyMessage("benchmark start: edit.clear");
            if (!SelectionEmpty(canvas.selectionBounds)) {
                SelectionClear(bench.window);
            }
            break;
        }
        default:
            break;
    }
    return false;
}

// debug.benchmark: a new tab with kBenchmarkLayers layers, which BenchmarkUpdate paints, navigates, manipulates
// selections on, saves, opens again and exports.
void AppBenchmarkStart(Window window) noexcept {
    ZoneScopedN("AppBenchmarkStart");
    AppState& app = gAppState;
    if (ActionBlocked(window, ActionId::DebugBenchmark, 0) != Text::Count_) {
        return;
    }
    if (const auto res = AppCanvasNew(window); !res) {
        MIDORI_LOG_ERROR("benchmark: no canvas: {}", ErrorMessage(res.error()));
        return;
    }
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return;
    }
    for (std::uint32_t i = 1; i < kBenchmarkLayers; ++i) {
        AppLayerNew(window, false);
    }
    const auto now = std::chrono::steady_clock::now();
    app.benchmark = BenchmarkState{
        .results = {},
        .status = "Compiling built-in brush...",
        .file = {},
        .outputPath = app.benchmark.outputPath,
        .totalStart = now,
        .phaseStart = now,
        .frameTime = now,
        .lastProgress = now,
        .totalMs = 0.0,
        .frameMax = 0.0,
        .progress = 0.0f,
        .step = 0,
        .selectionStep = 0,
        .idleUpdates = 0,
        .canvas = app.canvasViews[view].canvas,
        .view = view,
        .window = window,
        .phase = BenchmarkPhase::Paint,
        .exitOnComplete = app.benchmark.exitOnComplete,
        .selectionSubActive = false,
        .cancelRequested = false,
        .finishedDialog = false,
        .finishedOk = false,
    };
    MIDORI_LOG_INFO("benchmark: started, {} {} {}", MIDORI_VERSION_STRING, MIDORI_PROFILE, MIDORI_COMPILER);
}

// Appended to benchmarks.csv beside preferences.json, and optionally written as JSON to --benchmark-out.
void BenchmarkWrite() noexcept {
    const BenchmarkState& bench = gAppState.benchmark;
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());

    if (!bench.outputPath.empty()) {
        std::error_code ec;
        if (bench.outputPath.has_parent_path()) {
            std::filesystem::create_directories(bench.outputPath.parent_path(), ec);
        }
        std::ofstream json(bench.outputPath, std::ios::binary | std::ios::trunc);
        if (json) {
            json << "{\n";
            json << std::format("  \"date\": \"{:%F %T}\",\n", now);
            json << std::format("  \"version\": \"{}\",\n", MIDORI_VERSION_STRING);
            json << std::format("  \"profile\": \"{}\",\n", MIDORI_PROFILE);
            json << std::format("  \"compiler\": \"{}\",\n", MIDORI_COMPILER);
            json << std::format("  \"architecture\": \"{}\",\n", MIDORI_ARCHITECTURE);
            json << "  \"results_ms\": {\n";
            for (std::size_t i = 0; i < bench.results.size(); ++i) {
                const BenchmarkResult& result = bench.results[i];
                const std::string_view comma = (i + 1 < bench.results.size()) ? "," : "";
                json << std::format("    \"{}\": {:.3f}{}\n", result.name, result.milliseconds, comma);
            }
            json << "  }\n}\n";
            if (!json) {
                MIDORI_LOG_WARN("benchmark: writing {} failed", PathUtf8(bench.outputPath));
            }
        } else {
            MIDORI_LOG_WARN("benchmark: opening {} failed", PathUtf8(bench.outputPath));
        }
    }

    const auto settings = PlatformUserSettingsPath();
    if (!settings) {
        return;
    }
    const std::filesystem::path path = *settings / MIDORI_NAME / "benchmarks.csv";
    std::error_code ec;
    const bool header = !std::filesystem::exists(path, ec);
    std::ofstream file(path, std::ios::binary | std::ios::app);
    if (header) {
        file << "date,version,profile,compiler";
        for (const BenchmarkResult& result : bench.results) {
            file << ',' << result.name << " (ms)";
        }
        file << '\n';
    }
    file << std::format("{:%F %T},{},{},{}", now, MIDORI_VERSION_STRING, MIDORI_PROFILE, MIDORI_COMPILER);
    for (const BenchmarkResult& result : bench.results) {
        file << std::format(",{:.1f}", result.milliseconds);
    }
    file << '\n';
    if (!file) {
        MIDORI_LOG_WARN("benchmark: writing {} failed", PathUtf8(path));
    }
}

// The benchmark's tab closed, its files deleted; results stay for the finished dialog and statistics window.
void BenchmarkEnd(bool completed) noexcept {
    BenchmarkState& bench = gAppState.benchmark;
    bench.totalMs = MillisecondsSince(bench.totalStart);
    if (AppTransforming()) {
        AppTransformEnd(false);
    }
    if (AppColorAdjusting()) {
        AppColorAdjustEnd(false);
    }
    if (completed) {
        BenchmarkWrite();
        BenchmarkSetStatus(1.0f, "Finished");
    } else if (bench.cancelRequested) {
        bench.status = "Cancelled";
    } else if (bench.status.empty()) {
        bench.status = "Stopped";
    }
    if (bench.view != kCanvasViewInvalid && gAppState.canvasViews[bench.view].id == bench.view) {
        CanvasViewDetach(bench.view);
    }
    std::error_code ec;
    if (!bench.file.empty()) {
        std::filesystem::remove(bench.file, ec);
        std::filesystem::path png = bench.file;
        std::filesystem::remove(png.replace_extension(".png"), ec);
    }
    const bool exitApp = bench.exitOnComplete;
    bench.file.clear();
    bench.phase = BenchmarkPhase::None;
    bench.selectionSubActive = false;
    bench.cancelRequested = false;
    bench.exitOnComplete = false;
    bench.finishedOk = completed;
    bench.finishedDialog = !exitApp;
    MIDORI_LOG_INFO("benchmark: {} in {:.1f} ms", completed ? "finished" : "stopped", bench.totalMs);
    if (exitApp) {
        (void)AppQuit();
    }
}

// Each update advances the active phase, updates the progress bar, and guards against stalls with a watchdog.
void BenchmarkUpdate() noexcept {
    AppState& app = gAppState;
    BenchmarkState& bench = app.benchmark;
    if (bench.phase == BenchmarkPhase::None) {
        return;
    }
    ZoneScopedN("BenchmarkUpdate");
    if (bench.cancelRequested) {
        MIDORI_LOG_INFO("benchmark: cancelled by user");
        BenchmarkEnd(false);
        return;
    }
    const auto windowState = WindowGetState(bench.window);
    if (!windowState || bench.view == kCanvasViewInvalid || app.canvasViews[bench.view].id != bench.view
        || app.canvasViews[bench.view].canvas != bench.canvas) {
        MIDORI_LOG_WARN("benchmark: stopped, its tab or window closed");
        bench.view = kCanvasViewInvalid;
        bench.status = "Stopped (tab or window closed)";
        BenchmarkEnd(false);
        return;
    }
    if (std::chrono::steady_clock::now() - bench.lastProgress > kBenchmarkWatchdog) {
        BenchmarkLogStuckReason();
        BenchmarkEnd(false);
        return;
    }

    CanvasViewState& view = app.canvasViews[bench.view];
    switch (bench.phase) {
        case BenchmarkPhase::Paint: {
            if (app.stroke.canvas != kCanvasInvalid) {
                return;
            }
            constexpr std::uint32_t kTotalStrokes = kBenchmarkLayers * kBenchmarkStrokes;
            if (bench.step < kTotalStrokes) {
                if (const ToolShader& builtIn = app.tools.shaders[0]; !GraphicsBrushLoaded(0)) {
                    if (!builtIn.error.empty()) {
                        MIDORI_LOG_ERROR("benchmark: the built-in brush does not compile: {}", builtIn.error);
                        bench.status = "Failed: built-in brush did not compile";
                        BenchmarkEnd(false);
                    } else if (!builtIn.compiling && !builtIn.ready) {
                        BrushShaderLoad(0);
                    }
                    return;
                }
                if (bench.step == 0) {
                    bench.phaseStart = std::chrono::steady_clock::now();
                }
                const std::uint32_t next = bench.step + 1;
                BenchmarkSetStatus(0.30f * (static_cast<float>(next) / static_cast<float>(kTotalStrokes)),
                                   std::format("Painting strokes ({}/{})", next, kTotalStrokes));
                BenchmarkStroke(bench.step++);
                BenchmarkTouchProgress();
                return;
            }
            if (!BenchmarkSettled()) {
                return;
            }
            BenchmarkRecord("paint", MillisecondsSince(bench.phaseStart));
            bench.phase = BenchmarkPhase::Navigate;
            bench.step = 0;
            bench.idleUpdates = 0;
            bench.phaseStart = std::chrono::steady_clock::now();
            bench.frameTime = bench.phaseStart;
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::Navigate: {
            const auto now = std::chrono::steady_clock::now();
            bench.frameMax =
                std::max(bench.frameMax, std::chrono::duration<double, std::milli>(now - bench.frameTime).count());
            bench.frameTime = now;
            if (bench.step < kBenchmarkFrames) {
                const double t = static_cast<double>(bench.step++) / (kBenchmarkFrames - 1);
                view.viewport = ViewportSnap(BenchmarkViewport(view, windowState->dpiScale, t), windowState->dpiScale);
                BenchmarkSetStatus(0.30f + (0.15f * (static_cast<float>(bench.step) / static_cast<float>(kBenchmarkFrames))),
                                   std::format("Navigating ({}/{})", bench.step, kBenchmarkFrames));
                BenchmarkTouchProgress();
                return;
            }
            if (!BenchmarkSettled()) {
                return;
            }
            BenchmarkRecord("navigate", MillisecondsSince(bench.phaseStart));
            BenchmarkRecord("slowest frame", bench.frameMax);
            bench.phase = BenchmarkPhase::Selection;
            bench.step = 0;
            bench.selectionStep = 0;
            bench.selectionSubActive = false;
            bench.idleUpdates = 0;
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::Selection: {
            if (!BenchmarkSelectionUpdate()) {
                return;
            }
            bench.phase = BenchmarkPhase::Layers;
            bench.step = 0;
            bench.subStep = 0;
            bench.subActive = false;
            bench.idleUpdates = 0;
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::Layers: {
            if (!BenchmarkLayersUpdate()) {
                return;
            }
            bench.phase = BenchmarkPhase::History;
            bench.step = 0;
            bench.subStep = 0;
            bench.subActive = false;
            bench.idleUpdates = 0;
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::History: {
            if (!BenchmarkHistoryUpdate()) {
                return;
            }
            bench.phase = BenchmarkPhase::Edit;
            bench.step = 0;
            bench.subStep = 0;
            bench.subActive = false;
            bench.idleUpdates = 0;
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::Edit: {
            if (!BenchmarkEditUpdate()) {
                return;
            }
            BenchmarkSetStatus(0.90f, "Saving and reopening scene...");
            BenchmarkTouchProgress();
            std::error_code ec;
            const auto stamp =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count();
            bench.file = std::filesystem::temp_directory_path(ec) / std::format("midori-benchmark-{}.mori", stamp);
            std::filesystem::remove(bench.file, ec);
            auto start = std::chrono::steady_clock::now();
            if (const auto saved = CanvasSaveAs(bench.canvas, bench.file); !saved) {
                MIDORI_LOG_ERROR("benchmark: save failed: {}", ErrorMessage(saved.error()));
                bench.status = "Failed: could not save scene";
                BenchmarkEnd(false);
                return;
            }
            BenchmarkRecord("save", MillisecondsSince(start));
            CanvasViewDetach(bench.view);
            bench.view = kCanvasViewInvalid;
            start = std::chrono::steady_clock::now();
            const auto opened = CanvasOpen(bench.file);
            if (!opened) {
                MIDORI_LOG_ERROR("benchmark: open failed: {}", ErrorMessage(opened.error()));
                bench.status = "Failed: could not reopen scene";
                BenchmarkEnd(false);
                return;
            }
            BenchmarkRecord("open", MillisecondsSince(start));
            if (const auto shown = WindowShowCanvas(bench.window, *opened); !shown) {
                MIDORI_LOG_ERROR("benchmark: the saved scene not shown: {}", ErrorMessage(shown.error()));
                bench.status = "Failed: could not show reopened scene";
                BenchmarkEnd(false);
                return;
            }
            bench.canvas = *opened;
            bench.view = WindowCanvasView(bench.window);
            AppLayoutUpdate(bench.window);
            app.canvasViews[bench.view].viewport =
                BenchmarkViewport(app.canvasViews[bench.view], windowState->dpiScale, 0.0);
            bench.phase = BenchmarkPhase::Open;
            bench.idleUpdates = 0;
            bench.phaseStart = start;
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::Open: {
            BenchmarkSetStatus(0.93f, "Waiting for reopened scene to show...");
            if (!BenchmarkSettled()) {
                return;
            }
            BenchmarkRecord("open until shown", MillisecondsSince(bench.phaseStart));
            ExportRegion region{};
            if (!ExportRegionGet(app.canvases[bench.canvas], region)) {
                MIDORI_LOG_ERROR("benchmark: the saved scene holds no painted tile");
                bench.status = "Failed: saved scene holds no painted tile";
                BenchmarkEnd(false);
                return;
            }
            std::filesystem::path png = bench.file;
            ExportStart(bench.window, app.canvases[bench.canvas], region, png.replace_extension(".png"),
                        app.canvases[bench.canvas].backgroundColor);
            bench.phase = BenchmarkPhase::Export;
            bench.idleUpdates = 0;
            bench.phaseStart = std::chrono::steady_clock::now();
            BenchmarkSetStatus(0.95f, "Exporting PNG...");
            BenchmarkTouchProgress();
            return;
        }
        case BenchmarkPhase::Export: {
            if (app.exporting.canvas != kCanvasInvalid) {
                const std::size_t remaining = app.exporting.remaining.size();
                if (remaining != bench.step) {
                    bench.step = static_cast<std::uint32_t>(remaining);
                    BenchmarkTouchProgress();
                }
                BenchmarkSetStatus(0.95f, std::format("Exporting PNG ({} tiles left)...", remaining));
            }
            if (!BenchmarkSettled()) {
                return;
            }
            BenchmarkRecord("export", MillisecondsSince(bench.phaseStart));
            BenchmarkEnd(true);
            return;
        }
        case BenchmarkPhase::None:
            return;
    }
}

// The drag's tiles to its canvas's checked tags, then no drag.
void TagDragEnd() noexcept {
    TagDragState& drag = gAppState.tagDrag;
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[drag.view].canvas];
    if (const std::uint64_t checked = canvas.tagsChecked & canvas.tags; checked != 0) {
        const bool wasModified = canvas.modified;
        TagsApply(canvas, TagShapeTiles(drag.shape, drag.points), drag.subtract, checked);
        canvas.modified = true;
        CanvasEdited(canvas.id, wasModified);
    }
    drag = {};
}

// Left drag with a Tags tool. Like a stroke, releases and focus loss end it even when the UI wants them. Returns true
// when the event belongs to the drag.
[[nodiscard]] bool TagDrag(const Event& event, bool uiWants) noexcept {
    ZoneScopedN("TagDrag");
    // Finer than a tile is no use; the cap bounds a lasso's cost.
    constexpr double kSpacing = kTileSize / 16.0;
    constexpr std::size_t kPointsMax = 4096;
    TagDragState& drag = gAppState.tagDrag;
    const bool dragging = drag.view != kCanvasViewInvalid;
    switch (event.type) {
        case EventType::Button: {
            if (event.button.button != Button::Left) {
                return false;
            }
            if (event.button.inputState == InputState::Release) {
                if (dragging) {
                    TagDragEnd();
                }
                return dragging;
            }
            const ToolState& tool = ToolCurrent(gAppState.tools);
            const CanvasView view = WindowCanvasView(event.button.window);
            if (event.button.inputState != InputState::Press || uiWants || view == kCanvasViewInvalid || dragging
                || tool.target != ToolTarget::Tags || gAppState.stroke.canvas != kCanvasInvalid) {
                return false;
            }
            const auto point = CanvasPointUnderPointer(view, 1.0f);
            if (!point) {
                return false;
            }
            // Only adding and subtracting mean something for tags: every other operation adds.
            drag = TagDragState{
                .points = {TagPoint{.x = point->x, .y = point->y}},
                .view = view,
                .shape = tool.shape,
                .subtract = SelectionOpHeld() == SelectionOp::Subtract,
            };
            return true;
        }
        case EventType::Pointer: {
            if (!dragging || gAppState.canvasViews[drag.view].window != event.pointer.window) {
                return false;
            }
            if (const auto point = CanvasPointUnderPointer(drag.view, 1.0f)) {
                const TagPoint to{.x = point->x, .y = point->y};
                if (drag.shape == ToolShape::Box) {
                    drag.points.resize(1);
                    drag.points.push_back(to);
                } else if (drag.points.size() < kPointsMax
                           && std::hypot(to.x - drag.points.back().x, to.y - drag.points.back().y) >= kSpacing) {
                    drag.points.push_back(to);
                }
            }
            return true;
        }
        case EventType::WindowFocus:
            if (dragging && !event.windowFocus.focused) {
                TagDragEnd();
            }
            return false;
        default:
            return false;
    }
}

void ExportZoneDragCancel() noexcept {
    ExportZoneDragState& drag = gAppState.exportZoneDrag;
    if (drag.mode == ExportZoneDragMode::None || drag.view == kCanvasViewInvalid) {
        drag = {};
        return;
    }
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[drag.view].canvas];
    if (drag.mode == ExportZoneDragMode::Move) {
        for (const ExportZoneDragState::SavedPos& saved : drag.moved) {
            if (ExportZone* zone = ExportZoneFind(canvas.exportZones, saved.id)) {
                zone->x = saved.x;
                zone->y = saved.y;
            }
        }
        canvas.modified = drag.wasModified;
        CanvasTitlesUpdate(canvas.id);
    } else if (drag.mode == ExportZoneDragMode::Resize) {
        if (ExportZone* zone = ExportZoneFind(canvas.exportZones, drag.zoneId)) {
            *zone = drag.resizeStart;
        }
        canvas.modified = drag.wasModified;
        CanvasTitlesUpdate(canvas.id);
    }
    drag = {};
}

void ExportZoneDragApply(CanvasPoint point) noexcept {
    ExportZoneDragState& drag = gAppState.exportZoneDrag;
    if (drag.mode == ExportZoneDragMode::None || drag.view == kCanvasViewInvalid) {
        return;
    }
    drag.currentX = point.x;
    drag.currentY = point.y;
    const CanvasViewState& viewState = gAppState.canvasViews[drag.view];
    CanvasState& canvas = gAppState.canvases[viewState.canvas];
    const bool shift = HasAnyFlag(gAppState.keyMods, KeyMod::Shift);
    const bool alt = HasAnyFlag(gAppState.keyMods, KeyMod::Alt);
    if (drag.mode == ExportZoneDragMode::Move) {
        double dx = point.x - drag.startX;
        double dy = point.y - drag.startY;
        if (alt) {
            const double rot = static_cast<double>(viewState.viewport.rot);
            const double vc = std::cos(rot);
            const double vs = std::sin(rot);
            const double vx = (dx * vc) - (dy * vs);
            const double vy = (dx * vs) + (dy * vc);
            if (std::abs(vx) >= std::abs(vy)) {
                dx = vx * vc;
                dy = -vx * vs;
            } else {
                dx = vy * vs;
                dy = vy * vc;
            }
        }
        const auto stepX = static_cast<std::int64_t>(std::llround(dx));
        const auto stepY = static_cast<std::int64_t>(std::llround(dy));
        for (const ExportZoneDragState::SavedPos& saved : drag.moved) {
            if (ExportZone* zone = ExportZoneFind(canvas.exportZones, saved.id)) {
                const std::int64_t nextX = saved.x + stepX;
                const std::int64_t nextY = saved.y + stepY;
                if (zone->x != nextX || zone->y != nextY) {
                    zone->x = nextX;
                    zone->y = nextY;
                    drag.movedAny = true;
                    canvas.modified = true;
                }
            }
        }
    } else if (drag.mode == ExportZoneDragMode::Resize) {
        if (ExportZone* zone = ExportZoneFind(canvas.exportZones, drag.zoneId)) {
            const ExportZone resized =
                ExportZoneResize(drag.resizeStart, drag.handleX, drag.handleY, point.x, point.y, shift);
            if (zone->x != resized.x || zone->y != resized.y || zone->width != resized.width
                || zone->height != resized.height) {
                zone->x = resized.x;
                zone->y = resized.y;
                zone->width = resized.width;
                zone->height = resized.height;
                drag.movedAny = true;
                canvas.modified = true;
            }
        }
    }
}

void ExportZoneDragEnd() noexcept {
    ExportZoneDragState& drag = gAppState.exportZoneDrag;
    if (drag.mode == ExportZoneDragMode::None || drag.view == kCanvasViewInvalid) {
        drag = {};
        return;
    }
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[drag.view].canvas];
    if (drag.mode == ExportZoneDragMode::Create) {
        std::int64_t x = 0;
        std::int64_t y = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        if (ExportZoneFromPoints(drag.startX, drag.startY, drag.currentX, drag.currentY, x, y, width, height)) {
            for (ExportZone& existing : canvas.exportZones) {
                existing.selected = false;
            }
            const bool wasModified = canvas.modified;
            canvas.exportZones.push_back(ExportZone{
                .path = {},
                .x = x,
                .y = y,
                .width = width,
                .height = height,
                .id = canvas.nextExportZoneId++,
                .background = true,
                .selected = true,
            });
            canvas.modified = true;
            CanvasEdited(canvas.id, wasModified);
        }
    } else if (drag.movedAny) {
        CanvasEdited(canvas.id, drag.wasModified);
    }
    drag = {};
}

void RulerSetSelected(Ruler& ruler, bool selected) noexcept {
    ruler.selected = selected;
    if (RulerIsSymmetry(ruler.kind)) {
        ruler.enabled = selected;
    } else if (ruler.kind == RulerKind::Perspective && selected) {
        ruler.enabled = true;
    }
}

void RulerActivatePerspective(CanvasState& canvas, std::uint32_t activeId) noexcept {
    bool changed = false;
    for (Ruler& r : canvas.rulers) {
        if (r.kind == RulerKind::Perspective) {
            const bool next = r.id == activeId;
            if (r.enabled != next) {
                r.enabled = next;
                changed = true;
            }
            if (next) {
                r.selected = true;
            }
        }
    }
    if (changed) {
        const bool wasModified = canvas.modified;
        canvas.modified = true;
        CanvasEdited(canvas.id, wasModified);
    }
}

// Applies the current pointer position to an active ruler drag.
void RulerDragApply(CanvasPoint point) noexcept {
    RulerDragState& drag = gAppState.rulerDrag;
    if (drag.mode == RulerDragMode::None || drag.view == kCanvasViewInvalid) {
        return;
    }
    const CanvasViewState& viewState = gAppState.canvasViews[drag.view];
    CanvasState& canvas = gAppState.canvases[viewState.canvas];
    const bool shift = HasAnyFlag(gAppState.keyMods, KeyMod::Shift);
    drag.currentX = point.x;
    drag.currentY = point.y;
    if (drag.mode == RulerDragMode::Create) {
        if (shift) {
            RulerAngleSnap(drag.startX, drag.startY, drag.currentX, drag.currentY);
        }
        return;
    }
    if (drag.mode == RulerDragMode::Move) {
        double dx = point.x - drag.startX;
        double dy = point.y - drag.startY;
        if (shift) {
            if (std::abs(dx) >= std::abs(dy)) {
                dy = 0.0;
            } else {
                dx = 0.0;
            }
        }
        bool changed = false;
        for (const RulerDragState::SavedRuler& saved : drag.moved) {
            if (Ruler* ruler = RulerFind(canvas.rulers, saved.id)) {
                if (ruler->kind == RulerKind::SymmetryRadial) {
                    const double nextX = saved.radial.cx + dx;
                    const double nextY = saved.radial.cy + dy;
                    if (ruler->radial.cx != nextX || ruler->radial.cy != nextY) {
                        ruler->radial.cx = nextX;
                        ruler->radial.cy = nextY;
                        changed = true;
                    }
                } else if (ruler->kind == RulerKind::Perspective) {
                    PerspectiveRuler next = saved.perspective;
                    PerspectiveRigTranslate(next, dx, dy);
                    if (ruler->perspective.centerX != next.centerX || ruler->perspective.centerY != next.centerY) {
                        ruler->perspective = next;
                        changed = true;
                    }
                } else {
                    const LineRuler next{
                        .ax = saved.line.ax + dx,
                        .ay = saved.line.ay + dy,
                        .bx = saved.line.bx + dx,
                        .by = saved.line.by + dy,
                    };
                    if (ruler->line.ax != next.ax || ruler->line.ay != next.ay || ruler->line.bx != next.bx
                        || ruler->line.by != next.by) {
                        ruler->line = next;
                        changed = true;
                    }
                }
            }
        }
        if (changed) {
            drag.movedAny = true;
            const bool wasModified = canvas.modified;
            canvas.modified = true;
            CanvasEdited(canvas.id, wasModified);
        }
        return;
    }
    if (drag.mode == RulerDragMode::Handle) {
        Ruler* ruler = RulerFind(canvas.rulers, drag.rulerId);
        if (!ruler) {
            return;
        }
        if (ruler->kind == RulerKind::Line || ruler->kind == RulerKind::SymmetryAxial) {
            const double anchorX = drag.handleIndex == 0 ? drag.handleStart.line.bx : drag.handleStart.line.ax;
            const double anchorY = drag.handleIndex == 0 ? drag.handleStart.line.by : drag.handleStart.line.ay;
            double targetX = point.x;
            double targetY = point.y;
            if (shift) {
                RulerAngleSnap(anchorX, anchorY, targetX, targetY);
            }
            // Prevent collapsing both endpoints onto the same point.
            if (std::hypot(targetX - anchorX, targetY - anchorY) <= 1e-3) {
                return;
            }
            LineRuler next = drag.handleStart.line;
            if (drag.handleIndex == 0) {
                next.ax = targetX;
                next.ay = targetY;
            } else {
                next.bx = targetX;
                next.by = targetY;
            }
            if (ruler->line.ax != next.ax || ruler->line.ay != next.ay || ruler->line.bx != next.bx
                || ruler->line.by != next.by) {
                ruler->line = next;
                drag.movedAny = true;
                const bool wasModified = canvas.modified;
                canvas.modified = true;
                CanvasEdited(canvas.id, wasModified);
            }
        } else if (ruler->kind == RulerKind::SymmetryRadial && drag.handleIndex == 1) {
            const double dx = point.x - drag.handleStart.radial.cx;
            const double dy = point.y - drag.handleStart.radial.cy;
            if (std::hypot(dx, dy) <= 1e-3) {
                return;
            }
            double angle = std::atan2(dy, dx);
            if (shift) {
                angle = std::round(angle / kRulerAngleSnapRadians) * kRulerAngleSnapRadians;
            }
            if (ruler->radial.angle != angle) {
                ruler->radial.angle = angle;
                drag.movedAny = true;
                const bool wasModified = canvas.modified;
                canvas.modified = true;
                CanvasEdited(canvas.id, wasModified);
            }
        } else if (ruler->kind == RulerKind::Perspective) {
            PerspectiveRuler next = drag.handleStart.perspective;
            bool modified = false;
            if (drag.handleIndex < kPerspectiveAxesMax) {
                const std::uint8_t axisIdx = drag.handleIndex;
                if (shift && next.mode != PerspectiveMode::OnePoint && (axisIdx == 0 || axisIdx == 2)) {
                    // Shift-dragging a horizontal VP (X = 0 or Z = 2) rotates both horizontal VPs orthogonally along
                    // the horizon.
                    const double rollRad = next.rollDegrees * (std::numbers::pi / 180.0);
                    const double ux = std::cos(rollRad);
                    const double uy = std::sin(rollRad);
                    const double localU = ((point.x - next.centerX) * ux) + ((point.y - next.centerY) * uy);
                    const double fovRad =
                        std::clamp(next.fovDegrees, kPerspectiveFovMin, kPerspectiveFovMax) * (std::numbers::pi / 180.0);
                    const double f = (std::max(next.refSize, 1.0) * 0.5) / std::max(std::tan(fovRad * 0.5), 1e-4);
                    const double cosP = next.mode == PerspectiveMode::ThreePoint
                                            ? std::max(std::cos(next.pitchDegrees * (std::numbers::pi / 180.0)), 1e-3)
                                            : 1.0;
                    double yawRad = 0.0;
                    if (axisIdx == 0) {
                        yawRad = std::atan2(-f, localU * cosP);
                    } else {
                        yawRad = std::atan2(localU * cosP, f);
                    }
                    double yawDeg = yawRad * (180.0 / std::numbers::pi);
                    if (yawDeg < kPerspectiveYawMin) {
                        yawDeg += 180.0;
                    } else if (yawDeg > kPerspectiveYawMax) {
                        yawDeg -= 180.0;
                    }
                    next.yawDegrees = std::clamp(yawDeg, kPerspectiveYawMin, kPerspectiveYawMax);
                    PerspectiveRigRebuild(next);
                    modified = true;
                } else {
                    PerspectiveAxisSetVp(next.axes[axisIdx], point.x, point.y);
                    PerspectiveSyncParamsFromAxes(next);
                    modified = true;
                }
            } else if (drag.handleIndex >= kPerspectiveHandleGuideBase
                       && drag.handleIndex < kPerspectiveHandleGuideBase + (kPerspectiveAxesMax * 4)) {
                const std::uint8_t rel = static_cast<std::uint8_t>(drag.handleIndex - kPerspectiveHandleGuideBase);
                const std::uint8_t axisIdx = rel / 4;
                const std::uint8_t ptIdx = rel % 4;
                PerspectiveAxis& axis = next.axes[axisIdx];
                LineRuler& leg = ptIdx < 2 ? axis.guideA : axis.guideB;
                const bool isA = (ptIdx % 2) == 0;
                const double anchorX = isA ? leg.bx : leg.ax;
                const double anchorY = isA ? leg.by : leg.ay;
                double targetX = point.x;
                double targetY = point.y;
                if (shift) {
                    RulerAngleSnap(anchorX, anchorY, targetX, targetY);
                }
                if (std::hypot(targetX - anchorX, targetY - anchorY) > 1e-3) {
                    if (isA) {
                        leg.ax = targetX;
                        leg.ay = targetY;
                    } else {
                        leg.bx = targetX;
                        leg.by = targetY;
                    }
                    PerspectiveAxisUpdateFromGuides(axis);
                    PerspectiveSyncParamsFromAxes(next);
                    modified = true;
                }
            } else if (drag.handleIndex >= kPerspectiveHandleLegBase
                       && drag.handleIndex < kPerspectiveHandleLegBase + (kPerspectiveAxesMax * 2)) {
                // Dragging a guide leg's edge translates the entire leg while keeping its orientation.
                const std::uint8_t rel = static_cast<std::uint8_t>(drag.handleIndex - kPerspectiveHandleLegBase);
                const std::uint8_t axisIdx = rel / 2;
                const bool isGuideA = (rel % 2) == 0;
                double dx = point.x - drag.startX;
                double dy = point.y - drag.startY;
                if (shift) {
                    if (std::abs(dx) >= std::abs(dy)) {
                        dy = 0.0;
                    } else {
                        dx = 0.0;
                    }
                }
                PerspectiveAxis& axis = next.axes[axisIdx];
                LineRuler& leg = isGuideA ? axis.guideA : axis.guideB;
                leg.ax += dx;
                leg.ay += dy;
                leg.bx += dx;
                leg.by += dy;
                PerspectiveAxisUpdateFromGuides(axis);
                PerspectiveSyncParamsFromAxes(next);
                modified = true;
            }
            if (modified) {
                ruler->perspective = next;
                drag.movedAny = true;
                const bool wasModified = canvas.modified;
                canvas.modified = true;
                CanvasEdited(canvas.id, wasModified);
            }
        }
    }
}

void RulerDragCancel() noexcept {
    RulerDragState& drag = gAppState.rulerDrag;
    if (drag.mode == RulerDragMode::None || drag.view == kCanvasViewInvalid) {
        drag = {};
        return;
    }
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[drag.view].canvas];
    if (drag.mode == RulerDragMode::Move) {
        for (const RulerDragState::SavedRuler& saved : drag.moved) {
            if (Ruler* ruler = RulerFind(canvas.rulers, saved.id)) {
                ruler->line = saved.line;
                ruler->radial = saved.radial;
                ruler->perspective = saved.perspective;
            }
        }
        canvas.modified = drag.wasModified;
        CanvasTitlesUpdate(canvas.id);
    } else if (drag.mode == RulerDragMode::Handle) {
        if (Ruler* ruler = RulerFind(canvas.rulers, drag.rulerId)) {
            *ruler = drag.handleStart;
        }
        canvas.modified = drag.wasModified;
        CanvasTitlesUpdate(canvas.id);
    }
    drag = {};
}

void RulerDragEnd() noexcept {
    RulerDragState& drag = gAppState.rulerDrag;
    if ((drag.mode == RulerDragMode::Move || drag.mode == RulerDragMode::Handle) && drag.movedAny
        && drag.view != kCanvasViewInvalid) {
        CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[drag.view].canvas];
        AppRulerHistoryPush(canvas, std::move(drag.beforeDrag));
    } else if (drag.mode == RulerDragMode::Create && drag.view != kCanvasViewInvalid) {
        const CanvasViewState& viewState = gAppState.canvasViews[drag.view];
        CanvasState& canvas = gAppState.canvases[viewState.canvas];
        const ToolState& tool = ToolCurrent(gAppState.tools);
        const bool ctrl = HasAnyFlag(gAppState.keyMods, KeyMod::Ctrl);
        const double zoom = std::max(static_cast<double>(std::abs(viewState.viewport.zoomX)), 1e-6);
        const double screenDist = std::hypot(drag.currentX - drag.startX, drag.currentY - drag.startY) * zoom;
        if (tool.rulerKind == RulerKind::SymmetryRadial) {
            AppRulerHistoryPush(canvas, canvas.rulers);
            if (!ctrl) {
                for (Ruler& existing : canvas.rulers) {
                    if (RulerIsSymmetry(existing.kind)) {
                        RulerSetSelected(existing, false);
                    }
                }
            }
            const double angle =
                screenDist >= 3.0 ? std::atan2(drag.currentY - drag.startY, drag.currentX - drag.startX) : 0.0;
            const bool wasModified = canvas.modified;
            canvas.rulers.push_back(Ruler{
                .line = {},
                .radial =
                    RadialSymmetry{
                        .cx = drag.startX,
                        .cy = drag.startY,
                        .angle = angle,
                        .count = std::clamp(tool.radialCount, kRadialSymmetryMin, kRadialSymmetryMax),
                    },
                .perspective = {},
                .color = RulerDefaultColor(RulerKind::SymmetryRadial),
                .id = canvas.nextRulerId++,
                .kind = RulerKind::SymmetryRadial,
                .enabled = true,
                .selected = true,
            });
            canvas.modified = true;
            CanvasEdited(canvas.id, wasModified);
        } else if (tool.rulerKind == RulerKind::Perspective) {
            AppRulerHistoryPush(canvas, canvas.rulers);
            for (Ruler& existing : canvas.rulers) {
                if (existing.kind == RulerKind::Perspective) {
                    existing.enabled = false;
                    existing.selected = false;
                } else if (!ctrl && !RulerIsSymmetry(existing.kind)) {
                    RulerSetSelected(existing, false);
                }
            }
            const double viewSpan =
                std::max(static_cast<double>(std::min(viewState.rect.width, viewState.rect.height)) / zoom, 200.0);
            PerspectiveRuler rig{
                .centerX = drag.startX,
                .centerY = drag.startY,
                .refSize = viewSpan,
                .fovDegrees = static_cast<double>(tool.perspectiveFov),
                .horizonOffset = static_cast<double>(tool.perspectiveHorizon),
                .pitchDegrees = static_cast<double>(tool.perspectivePitch),
                .rollDegrees = static_cast<double>(tool.perspectiveRoll),
                .yawDegrees = static_cast<double>(tool.perspectiveYaw),
                .fisheye = static_cast<double>(tool.perspectiveFisheye),
                .gridDensity = static_cast<double>(tool.perspectiveGridDensity),
                .mode = tool.perspectiveMode,
                .selectedAxis = 0,
                .axes = {},
            };
            PerspectiveRigRebuild(rig);
            const bool wasModified = canvas.modified;
            canvas.rulers.push_back(Ruler{
                .line = {},
                .radial = {},
                .perspective = rig,
                .color = RulerDefaultColor(RulerKind::Perspective),
                .id = canvas.nextRulerId++,
                .kind = RulerKind::Perspective,
                .enabled = true,
                .selected = true,
            });
            canvas.modified = true;
            CanvasEdited(canvas.id, wasModified);
        } else if (screenDist >= 3.0) {
            // Require a real drag (>= 3 DIPs) for line/axial rulers so a plain click only deselects.
            AppRulerHistoryPush(canvas, canvas.rulers);
            const bool isSym = RulerIsSymmetry(tool.rulerKind);
            if (!ctrl) {
                for (Ruler& existing : canvas.rulers) {
                    if (RulerIsSymmetry(existing.kind) == isSym) {
                        RulerSetSelected(existing, false);
                    }
                }
            }
            const bool wasModified = canvas.modified;
            canvas.rulers.push_back(Ruler{
                .line = LineRuler{.ax = drag.startX, .ay = drag.startY, .bx = drag.currentX, .by = drag.currentY},
                .radial = {},
                .perspective = {},
                .color = RulerDefaultColor(tool.rulerKind),
                .id = canvas.nextRulerId++,
                .kind = tool.rulerKind,
                .enabled = true,
                .selected = true,
            });
            canvas.modified = true;
            CanvasEdited(canvas.id, wasModified);
        }
    }
    drag = {};
}

void AppRulerSnapToggle(Window window) noexcept {
    if (CanvasState* canvas = WindowCanvas(window)) {
        canvas->rulerSnap = !canvas->rulerSnap;
    }
}

void AppRulerSymmetryToggle(Window window) noexcept {
    if (CanvasState* canvas = WindowCanvas(window)) {
        canvas->symmetryEnabled = !canvas->symmetryEnabled;
    }
}

void AppRulerDelete(Window window, std::uint32_t rulerId) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    std::vector<Ruler> snapshot = canvas->rulers;
    const std::size_t before = canvas->rulers.size();
    if (rulerId != 0) {
        std::erase_if(canvas->rulers, [rulerId](const Ruler& r) { return r.id == rulerId; });
    } else {
        std::erase_if(canvas->rulers, [](const Ruler& r) { return r.selected; });
    }
    if (canvas->rulers.size() != before) {
        AppRulerHistoryPush(*canvas, std::move(snapshot));
        if (gAppState.strokeRulerId != 0 && !RulerFind(canvas->rulers, gAppState.strokeRulerId)) {
            gAppState.strokeRulerId = 0;
            gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
            gAppState.strokePerspectivePending = false;
        }
        const bool wasModified = canvas->modified;
        canvas->modified = true;
        CanvasEdited(canvas->id, wasModified);
    }
}

void AppRulerClear(Window window) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->rulers.empty()) {
        return;
    }
    AppRulerHistoryPush(*canvas, canvas->rulers);
    canvas->rulers.clear();
    gAppState.strokeRulerId = 0;
    gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
    gAppState.strokePerspectivePending = false;
    const bool wasModified = canvas->modified;
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppRulerToggleEnabled(Window window, std::uint32_t rulerId) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    if (Ruler* ruler = RulerFind(canvas->rulers, rulerId)) {
        AppRulerHistoryPush(*canvas, canvas->rulers);
        ruler->enabled = !ruler->enabled;
        if (RulerIsSymmetry(ruler->kind)) {
            ruler->selected = ruler->enabled;
        } else if (ruler->kind == RulerKind::Perspective && ruler->enabled) {
            RulerActivatePerspective(*canvas, ruler->id);
        }
        const bool wasModified = canvas->modified;
        canvas->modified = true;
        CanvasEdited(canvas->id, wasModified);
    }
}

// Left drag with a Ruler tool creates, moves or edits rulers on the canvas. Escape cancels a drag; Delete removes
// selected rulers.
[[nodiscard]] bool RulerEvent(const Event& event, bool uiWants) noexcept {
    ZoneScopedN("RulerEvent");
    RulerDragState& drag = gAppState.rulerDrag;
    const bool dragging = drag.mode != RulerDragMode::None;
    switch (event.type) {
        case EventType::Button: {
            if (event.button.button != Button::Left) {
                return false;
            }
            if (event.button.inputState == InputState::Release) {
                if (dragging) {
                    RulerDragEnd();
                }
                return dragging;
            }
            const ToolState& tool = ToolCurrent(gAppState.tools);
            const CanvasView view = WindowCanvasView(event.button.window);
            if (event.button.inputState != InputState::Press || uiWants || view == kCanvasViewInvalid || dragging
                || tool.target != ToolTarget::Ruler || gAppState.stroke.canvas != kCanvasInvalid) {
                return false;
            }
            const auto point = CanvasPointUnderPointer(view, 1.0f);
            if (!point) {
                return false;
            }
            const CanvasViewState& viewState = gAppState.canvasViews[view];
            CanvasState& canvas = gAppState.canvases[viewState.canvas];
            const double invZoom = 1.0 / std::max(static_cast<double>(std::abs(viewState.viewport.zoomX)), 1e-6);
            const RulerHit hit =
                RulerHitTest(canvas.rulers, point->x, point->y, kRulerHandleReachDips * invZoom,
                             kRulerLineReachDips * invZoom, kRulerRadialHandleDips * invZoom);
            const bool ctrl = HasAnyFlag(gAppState.keyMods, KeyMod::Ctrl);
            if (hit.mode == RulerDragMode::Handle) {
                Ruler* ruler = RulerFind(canvas.rulers, hit.id);
                if (!ruler) {
                    return false;
                }
                const bool wasSelected = ruler->selected;
                const bool isSym = RulerIsSymmetry(ruler->kind);
                if (!wasSelected) {
                    if (!ctrl) {
                        for (Ruler& other : canvas.rulers) {
                            if (RulerIsSymmetry(other.kind) == isSym) {
                                RulerSetSelected(other, other.id == hit.id);
                            }
                        }
                    } else {
                        RulerSetSelected(*ruler, true);
                    }
                    if (ruler->kind == RulerKind::Perspective) {
                        RulerActivatePerspective(canvas, ruler->id);
                    }
                    if (isSym) {
                        const bool wasModified = canvas.modified;
                        canvas.modified = true;
                        CanvasEdited(canvas.id, wasModified);
                    }
                    // Require a ruler to be selected before dragging its handles (prevents accidental tablet nudges).
                    return true;
                }
                if (ruler->kind == RulerKind::Perspective) {
                    RulerActivatePerspective(canvas, ruler->id);
                }
                drag = RulerDragState{
                    .moved = {},
                    .beforeDrag = canvas.rulers,
                    .handleStart = *ruler,
                    .startX = point->x,
                    .startY = point->y,
                    .currentX = point->x,
                    .currentY = point->y,
                    .rulerId = hit.id,
                    .view = view,
                    .mode = RulerDragMode::Handle,
                    .handleIndex = hit.handleIndex,
                    .wasModified = canvas.modified,
                    .movedAny = false,
                };
                return true;
            }
            if (hit.mode == RulerDragMode::Move) {
                Ruler* ruler = RulerFind(canvas.rulers, hit.id);
                if (!ruler) {
                    return false;
                }
                const bool wasSelected = ruler->selected;
                const bool isSym = RulerIsSymmetry(ruler->kind);
                if (ctrl) {
                    RulerSetSelected(*ruler, !ruler->selected);
                    if (ruler->kind == RulerKind::Perspective && ruler->selected) {
                        RulerActivatePerspective(canvas, ruler->id);
                    }
                    if (isSym) {
                        const bool wasModified = canvas.modified;
                        canvas.modified = true;
                        CanvasEdited(canvas.id, wasModified);
                    }
                    if (!wasSelected || !ruler->selected) {
                        return true;
                    }
                } else if (!wasSelected) {
                    for (Ruler& other : canvas.rulers) {
                        if (RulerIsSymmetry(other.kind) == isSym) {
                            RulerSetSelected(other, other.id == hit.id);
                        }
                    }
                    if (ruler->kind == RulerKind::Perspective) {
                        RulerActivatePerspective(canvas, ruler->id);
                    }
                    if (isSym) {
                        const bool wasModified = canvas.modified;
                        canvas.modified = true;
                        CanvasEdited(canvas.id, wasModified);
                    }
                    // Require a ruler to be selected before moving it (prevents accidental tablet nudges).
                    return true;
                }
                if (ruler->kind == RulerKind::Perspective && ruler->selected) {
                    RulerActivatePerspective(canvas, ruler->id);
                }
                drag = RulerDragState{
                    .moved = {},
                    .beforeDrag = canvas.rulers,
                    .handleStart = {},
                    .startX = point->x,
                    .startY = point->y,
                    .currentX = point->x,
                    .currentY = point->y,
                    .rulerId = hit.id,
                    .view = view,
                    .mode = RulerDragMode::Move,
                    .handleIndex = 0,
                    .wasModified = canvas.modified,
                    .movedAny = false,
                };
                for (const Ruler& selected : canvas.rulers) {
                    if (selected.selected && RulerIsSymmetry(selected.kind) == isSym) {
                        drag.moved.push_back(RulerDragState::SavedRuler{
                            .id = selected.id,
                            .line = selected.line,
                            .radial = selected.radial,
                            .perspective = selected.perspective,
                        });
                    }
                }
                return true;
            }
            if (!ctrl) {
                const bool toolIsSym = RulerIsSymmetry(tool.rulerKind);
                bool anySymChanged = false;
                for (Ruler& other : canvas.rulers) {
                    if (RulerIsSymmetry(other.kind) == toolIsSym) {
                        if (toolIsSym && other.enabled) {
                            anySymChanged = true;
                        }
                        RulerSetSelected(other, false);
                    }
                }
                if (anySymChanged) {
                    const bool wasModified = canvas.modified;
                    canvas.modified = true;
                    CanvasEdited(canvas.id, wasModified);
                }
            }
            drag = RulerDragState{
                .moved = {},
                .handleStart = {},
                .startX = point->x,
                .startY = point->y,
                .currentX = point->x,
                .currentY = point->y,
                .rulerId = 0,
                .view = view,
                .mode = RulerDragMode::Create,
                .handleIndex = 0,
                .wasModified = canvas.modified,
                .movedAny = false,
            };
            return true;
        }
        case EventType::Pointer:
            if (!dragging || gAppState.canvasViews[drag.view].window != event.pointer.window) {
                return false;
            }
            if (const auto point = CanvasPointUnderPointer(drag.view, 1.0f)) {
                RulerDragApply(CanvasPoint{.x = point->x, .y = point->y});
            }
            return true;
        case EventType::Key:
            if (dragging) {
                if (event.key.inputState == InputState::Press && event.key.key == Key::Escape) {
                    RulerDragCancel();
                    return true;
                }
                if (const auto point = CanvasPointUnderPointer(drag.view, 1.0f)) {
                    RulerDragApply(CanvasPoint{.x = point->x, .y = point->y});
                }
                return false;
            }
            if (!uiWants && event.key.inputState == InputState::Press
                && (event.key.key == Key::Left || event.key.key == Key::Right) && event.key.keyMods == KeyMod::None) {
                if (CanvasState* canvas = WindowCanvas(event.key.window)) {
                    const ToolState& tool = ToolCurrent(gAppState.tools);
                    if (AppActivePerspectiveRuler(*canvas) != nullptr) {
                        if (canvas->rulerSnap && tool.target == ToolTarget::Selection && tool.shape == ToolShape::Box) {
                            constexpr int kCount = static_cast<int>(PerspectivePlane::Count_);
                            const int step = event.key.key == Key::Right ? 1 : -1;
                            canvas->selectionPlane = static_cast<PerspectivePlane>(
                                (static_cast<int>(canvas->selectionPlane) + step + kCount) % kCount);
                            return true;
                        }
                        const bool perspAxisActive =
                            tool.target == ToolTarget::Ruler
                            || (canvas->rulerSnap
                                && ((tool.target == ToolTarget::Layer && tool.shape == ToolShape::Path)
                                    || (tool.target == ToolTarget::Selection && tool.shape == ToolShape::Lasso)));
                        if (perspAxisActive) {
                            AppRulerPerspectiveCycleAxis(event.key.window, event.key.key == Key::Right ? 1 : -1);
                            return true;
                        }
                    }
                }
            }
            if (!uiWants && event.key.inputState == InputState::Press
                && (event.key.key == Key::Delete || event.key.key == Key::Backspace)
                && ToolCurrent(gAppState.tools).target == ToolTarget::Ruler) {
                if (const CanvasState* canvas = WindowCanvas(event.key.window);
                    canvas && std::ranges::any_of(canvas->rulers, &Ruler::selected)) {
                    AppRulerDelete(event.key.window, 0);
                    return true;
                }
            }
            return false;
        case EventType::WindowFocus:
            if (dragging && !event.windowFocus.focused) {
                RulerDragEnd();
            }
            return false;
        default:
            return false;
    }
}

// Left drag with an ExportZone tool creates, moves or resizes export zones on the canvas. Escape cancels a drag.
[[nodiscard]] bool ExportZoneEvent(const Event& event, bool uiWants) noexcept {
    ZoneScopedN("ExportZoneEvent");
    ExportZoneDragState& drag = gAppState.exportZoneDrag;
    const bool dragging = drag.mode != ExportZoneDragMode::None;
    switch (event.type) {
        case EventType::Button: {
            if (event.button.button != Button::Left) {
                return false;
            }
            if (event.button.inputState == InputState::Release) {
                if (dragging) {
                    ExportZoneDragEnd();
                }
                return dragging;
            }
            const ToolState& tool = ToolCurrent(gAppState.tools);
            const CanvasView view = WindowCanvasView(event.button.window);
            if (event.button.inputState != InputState::Press || uiWants || view == kCanvasViewInvalid || dragging
                || tool.target != ToolTarget::ExportZone || gAppState.stroke.canvas != kCanvasInvalid) {
                return false;
            }
            const auto point = CanvasPointUnderPointer(view, 1.0f);
            if (!point) {
                return false;
            }
            const CanvasViewState& viewState = gAppState.canvasViews[view];
            CanvasState& canvas = gAppState.canvases[viewState.canvas];
            const double reach = kTransformHandleReachDips / std::max(std::abs(viewState.viewport.zoomX), 1e-6f);
            const ExportZoneHit hit = ExportZoneHitTest(canvas.exportZones, point->x, point->y, reach);
            const bool ctrl = HasAnyFlag(gAppState.keyMods, KeyMod::Ctrl);
            if (hit.mode == ExportZoneDragMode::Resize) {
                ExportZone* zone = ExportZoneFind(canvas.exportZones, hit.id);
                if (!zone) {
                    return false;
                }
                if (!zone->selected) {
                    if (!ctrl) {
                        for (ExportZone& other : canvas.exportZones) {
                            other.selected = other.id == hit.id;
                        }
                    } else {
                        zone->selected = true;
                    }
                    // Require an export zone to be selected before resizing it (prevents accidental stylus drift).
                    return true;
                }
                drag = ExportZoneDragState{
                    .moved = {},
                    .resizeStart = *zone,
                    .startX = point->x,
                    .startY = point->y,
                    .currentX = point->x,
                    .currentY = point->y,
                    .zoneId = hit.id,
                    .view = view,
                    .mode = ExportZoneDragMode::Resize,
                    .handleX = hit.handleX,
                    .handleY = hit.handleY,
                    .wasModified = canvas.modified,
                    .movedAny = false,
                };
                return true;
            }
            if (hit.mode == ExportZoneDragMode::Move) {
                ExportZone* zone = ExportZoneFind(canvas.exportZones, hit.id);
                if (!zone) {
                    return false;
                }
                const bool wasSelected = zone->selected;
                if (ctrl) {
                    zone->selected = !zone->selected;
                    if (!wasSelected || !zone->selected) {
                        return true;
                    }
                } else if (!wasSelected) {
                    for (ExportZone& other : canvas.exportZones) {
                        other.selected = other.id == hit.id;
                    }
                    // Require an export zone to be selected before moving it (prevents accidental stylus drift).
                    return true;
                }
                drag = ExportZoneDragState{
                    .moved = {},
                    .resizeStart = {},
                    .startX = point->x,
                    .startY = point->y,
                    .currentX = point->x,
                    .currentY = point->y,
                    .zoneId = hit.id,
                    .view = view,
                    .mode = ExportZoneDragMode::Move,
                    .handleX = 0,
                    .handleY = 0,
                    .wasModified = canvas.modified,
                    .movedAny = false,
                };
                for (const ExportZone& selected : canvas.exportZones) {
                    if (selected.selected) {
                        drag.moved.push_back(ExportZoneDragState::SavedPos{
                            .id = selected.id, .x = selected.x, .y = selected.y});
                    }
                }
                return true;
            }
            if (!ctrl) {
                for (ExportZone& other : canvas.exportZones) {
                    other.selected = false;
                }
            }
            drag = ExportZoneDragState{
                .moved = {},
                .resizeStart = {},
                .startX = point->x,
                .startY = point->y,
                .currentX = point->x,
                .currentY = point->y,
                .zoneId = 0,
                .view = view,
                .mode = ExportZoneDragMode::Create,
                .handleX = 0,
                .handleY = 0,
                .wasModified = canvas.modified,
                .movedAny = false,
            };
            return true;
        }
        case EventType::Pointer:
            if (!dragging || gAppState.canvasViews[drag.view].window != event.pointer.window) {
                return false;
            }
            if (const auto point = CanvasPointUnderPointer(drag.view, 1.0f)) {
                ExportZoneDragApply(CanvasPoint{.x = point->x, .y = point->y});
            }
            return true;
        case EventType::Key:
            if (!dragging) {
                return false;
            }
            if (event.key.inputState == InputState::Press && event.key.key == Key::Escape) {
                ExportZoneDragCancel();
                return true;
            }
            if (drag.mode == ExportZoneDragMode::Move || drag.mode == ExportZoneDragMode::Resize) {
                if (const auto point = CanvasPointUnderPointer(drag.view, 1.0f)) {
                    ExportZoneDragApply(CanvasPoint{.x = point->x, .y = point->y});
                }
            }
            return false;
        case EventType::WindowFocus:
            if (dragging && !event.windowFocus.focused) {
                ExportZoneDragEnd();
            }
            return false;
        default:
            return false;
    }
}

// The texel at the canvas point (x, y) of the level-`level` tile at `gridPos`, laid out in `pixels` as TileLevelBytes,
// premultiplied, from 0 to 1.
[[nodiscard]] std::array<float, 4> TileTexelAt(std::span<const std::byte> pixels, PixelFormat format, TileMip level,
                                               TileGridPos gridPos, double x, double y) noexcept {
    MIDORI_ASSERT(format == PixelFormat::RGBA8, "eyedropper reads RGBA8 only");
    const auto texel = [level](double pos, TileAxis origin) {
        const double local = std::clamp(std::floor(pos - (static_cast<double>(origin) * kTileSize)), 0.0,
                                        static_cast<double>(kTileSize - 1));
        return std::size_t{static_cast<std::uint32_t>(local) >> level};
    };
    const std::size_t offset =
        (texel(y, gridPos.y) * TileLevelPitch(level, format)) + (texel(x, gridPos.x) * PixelFormatTexelBytes(format));
    std::array<float, 4> value{};
    for (std::size_t c = 0; c < value.size(); ++c) {
        value[c] = static_cast<float>(std::to_integer<std::uint8_t>(pixels[offset + c])) / 255.0f;
    }
    return value;
}

// The color `view`'s canvas has at the canvas point, by `source`. Canvas: the root folder's tile there, at the level
// the view draws it, over the canvas's background; nothing while that tile is not loaded. Layer: the active layer's
// level-0 texel, wherever it is stored. Alpha 0 where there is none. Waits for the GPU, or the read.
[[nodiscard]] std::optional<Color::Srgb> EyedropperColorAt(CanvasView view, double x, double y,
                                                           EyedropperSource source) noexcept {
    ZoneScopedN("EyedropperColorAt");
    const CanvasViewState& viewState = gAppState.canvasViews[view];
    const CanvasState& canvas = gAppState.canvases[viewState.canvas];
    const TileGridPos gridPos{.x = static_cast<TileAxis>(std::floor(x / kTileSize)),
                              .y = static_cast<TileAxis>(std::floor(y / kTileSize))};
    std::array<float, 4> shown{};
    std::vector<std::byte> pixels(TileBytes(canvas.pixelFormat));
    if (source == EyedropperSource::Layer) {
        if (canvas.activeLayer == kLayerInvalid) {
            return Color::Srgb{};
        }
        const TileKey key = TileKeyMake(canvas.activeLayer, 0, gridPos);
        if (const auto res = CanvasTilesGet(canvas, std::span(&key, 1), pixels); !res) {
            MIDORI_LOG_ERROR("eyedropper: CanvasTilesGet failed: {}", ErrorMessage(res.error()));
            return std::nullopt;
        }
        shown = TileTexelAt(pixels, canvas.pixelFormat, 0, gridPos, x, y);
    } else if (const TileKey key = TileKeyMake(canvas.layersOrder.back(), 0, gridPos);
               canvas.tileIndices.contains(key)) {
        const TileMip level =
            TileDrawnLevel(canvas, key, TileLevelForZoom(viewState.viewport.zoomX, gAppState.tileLodBias));
        if (level == kTileMipMax) {
            return std::nullopt;
        }
        const auto found = canvas.tileIndices.find(TileKeyWithMip(key, level));
        MIDORI_ASSERT(found != canvas.tileIndices.end(), "drawn level {} of {:#018x} missing", level, key);
        if (const auto res = GraphicsTilesDownload(std::span(&canvas.tiles[found->second].cell, 1), pixels); !res) {
            MIDORI_LOG_ERROR("eyedropper: GraphicsTilesDownload failed: {}", ErrorMessage(res.error()));
            return std::nullopt;
        }
        shown = TileTexelAt(pixels, canvas.pixelFormat, level, gridPos, x, y);
    }
    // Premultiplied, like the renderer lays the canvas over its background.
    const Color::Srgb& background = canvas.backgroundColor;
    const float under = source == EyedropperSource::Canvas ? background.a * (1.0f - shown[3]) : 0.0f;
    const float alpha = shown[3] + under;
    if (alpha <= 0.0f) {
        return Color::Srgb{};
    }
    const auto channel = [alpha, under](float premultiplied, float backgroundChannel) {
        return std::clamp((premultiplied + (backgroundChannel * under)) / alpha, 0.0f, 1.0f);
    };
    return Color::Srgb{
        .r = channel(shown[0], background.r),
        .g = channel(shown[1], background.g),
        .b = channel(shown[2], background.b),
        .a = alpha,
    };
}

// The current color slot takes the color shown under the drag's last point, keeping its own alpha. Where nothing is
// shown it stays; while the tile there streams in, the next update tries again.
void EyedropperSample() noexcept {
    ZoneScopedN("EyedropperSample");
    EyedropperState& eyedropper = gAppState.eyedropper;
    const auto color = EyedropperColorAt(eyedropper.view, eyedropper.x, eyedropper.y, gAppState.tools.eyedropperSource);
    if (!color) {
        return;
    }
    eyedropper.moved = false;
    if (color->a <= 0.0f) {
        return;
    }
    ToolsState& tools = gAppState.tools;
    Color::Srgb& slot = tools.colors[tools.colorSlot];
    slot = Color::Srgb{.r = color->r, .g = color->g, .b = color->b, .a = slot.a};
}

// Left drag picks the color under the pointer while AppEyedropperActive. Like a stroke, releases and focus loss end it
// even when the UI wants them; letting go of tool.eyedropper does not. Returns true when the event belongs to the drag.
[[nodiscard]] bool Eyedropper(const Event& event, bool uiWants) noexcept {
    ZoneScopedN("Eyedropper");
    EyedropperState& eyedropper = gAppState.eyedropper;
    const bool picking = eyedropper.view != kCanvasViewInvalid;
    const auto follow = [] {
        EyedropperState& drag = gAppState.eyedropper;
        if (const auto point = CanvasPointUnderPointer(drag.view, 1.0f)) {
            drag.x = point->x;
            drag.y = point->y;
            drag.moved = true;
        }
    };
    switch (event.type) {
        case EventType::Button: {
            if (event.button.button != Button::Left) {
                return false;
            }
            if (event.button.inputState == InputState::Release) {
                if (picking) {
                    if (eyedropper.moved) {
                        EyedropperSample();
                    }
                    eyedropper = {};
                }
                return picking;
            }
            const CanvasView view = WindowCanvasView(event.button.window);
            if (event.button.inputState != InputState::Press || uiWants || view == kCanvasViewInvalid || picking
                || gAppState.stroke.canvas != kCanvasInvalid || !AppEyedropperActive()) {
                return false;
            }
            eyedropper.view = view;
            follow();
            return true;
        }
        case EventType::Pointer:
            if (!picking || gAppState.canvasViews[eyedropper.view].window != event.pointer.window) {
                return false;
            }
            follow();
            return true;
        case EventType::WindowFocus:
            if (picking && !event.windowFocus.focused) {
                eyedropper = {};
            }
            return false;
        default:
            return false;
    }
}

// Left drag paints or erases the active layer, by the current tool. Releases and focus loss end the stroke even when
// the UI wants them. Returns true when the event belongs to the stroke.
[[nodiscard]] bool Paint(const Event& event, bool uiWants) noexcept {
    ZoneScopedN("Paint");
    StrokeState& stroke = gAppState.stroke;
    const bool painting = stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape != StrokeShape::Transform
                       && stroke.shape != StrokeShape::ColorAdjust;
    switch (event.type) {
        case EventType::Button: {
            if (event.button.button != Button::Left) {
                return false;
            }
            if (event.button.inputState == InputState::Release) {
                if (painting) {
                    const bool wasModified = gAppState.canvases[stroke.canvas].modified;
                    StrokeEnd();
                    gAppState.strokeRulerId = 0;
                    gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
                    gAppState.strokePerspectivePending = false;
                    gAppState.strokeSelectPlane = {};
                    CanvasEdited(stroke.canvas, wasModified);
                }
                return painting;
            }
            const CanvasView view = WindowCanvasView(event.button.window);
            // An ended stroke the GPU has not finished yet blocks the next one for a frame at most, and so do undo
            // and redo steps waiting for their tiles. A merge blocks it until done.
            if (event.button.inputState != InputState::Press || uiWants || view == kCanvasViewInvalid
                || stroke.canvas != kCanvasInvalid) {
                return false;
            }
            const ToolState& tool = ToolCurrent(gAppState.tools);
            if (tool.target == ToolTarget::Tags || tool.target == ToolTarget::ExportZone
                || tool.target == ToolTarget::Ruler || AppEyedropperActive()) {
                return false;
            }
            const bool selecting = tool.target == ToolTarget::Selection;
            const bool liquifying = tool.target == ToolTarget::Liquify;
            if (const CanvasState& target = gAppState.canvases[gAppState.canvasViews[view].canvas];
                target.history.pending != 0 || target.merge.result != kLayerInvalid
                || (liquifying && LayersSelectedPaintable(target).empty())
                || (!selecting && !liquifying
                    && (!GraphicsBrushLoaded(tool.shader) || !LayerPaintable(target, target.activeLayer)))) {
                return false;
            }
            // The mouse has no pressure: 1 while a button is held.
            const float pressure = event.button.device == kDeviceSystem ? 1.0f : gAppState.pointerPressure;
            auto point = CanvasPointUnderPointer(view, pressure);
            if (!point) {
                return false;
            }
            gAppState.strokeRulerId = 0;
            gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
            gAppState.strokePerspectivePending = false;
            gAppState.strokeSelectPlane = {};
            const Canvas canvas = gAppState.canvasViews[view].canvas;
            const CanvasState& canvasState = gAppState.canvases[canvas];
            bool usePerspBoxSelect = false;
            if (selecting && tool.shape == ToolShape::Box && canvasState.rulerSnap
                && canvasState.selectionPlane != PerspectivePlane::None) {
                if (const Ruler* persp = AppActivePerspectiveRuler(canvasState)) {
                    const PerspectivePlaneFrame frame =
                        PerspectivePlaneBuild(persp->perspective, canvasState.selectionPlane, point->x, point->y);
                    if (frame.valid) {
                        gAppState.strokeSelectPlane = frame;
                        usePerspBoxSelect = true;
                    }
                }
            } else if ((!selecting && !liquifying && tool.shape == ToolShape::Path)
                       || (selecting && tool.shape == ToolShape::Lasso)) {
                const RulerSnap snap = AppRulerSnapForView(view, point->x, point->y, 0);
                if (snap.snapped) {
                    point->x = snap.x;
                    point->y = snap.y;
                    gAppState.strokeRulerId = snap.id;
                } else if (canvasState.rulerSnap) {
                    if (const Ruler* persp = AppActivePerspectiveRuler(canvasState)) {
                        gAppState.strokeRulerId = persp->id;
                        gAppState.strokeKnotX = point->x;
                        gAppState.strokeKnotY = point->y;
                        if (persp->perspective.selectedAxis != 0
                            && persp->perspective.selectedAxis <= kPerspectiveAxesMax
                            && persp->perspective.axes[persp->perspective.selectedAxis - 1].enabled) {
                            gAppState.strokePerspectiveAxis =
                                static_cast<std::uint8_t>(persp->perspective.selectedAxis - 1);
                            gAppState.strokePerspectivePending = false;
                        } else {
                            gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
                            gAppState.strokePerspectivePending = true;
                        }
                    }
                }
            }
            const bool wasModified = gAppState.canvases[canvas].modified;
            const StrokeShape selShape =
                (tool.shape == ToolShape::Lasso || usePerspBoxSelect) ? StrokeShape::Lasso : StrokeShape::Rect;
            const std::optional<StrokeBeginInfo> beginInfo =
                selecting ? SelectionBeginInfo(view, *point, selShape) : StrokeBeginInfoFromTool(view, *point);
            if (!beginInfo) {
                gAppState.strokeRulerId = 0;
                gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
                gAppState.strokePerspectivePending = false;
                gAppState.strokeSelectPlane = {};
                return false;
            }
            StrokeBegin(*beginInfo);
            if (!selecting && !liquifying && tool.blendMode != BlendMode::Erase) {
                ColorRecentPush(gAppState.tools, beginInfo->color);
            }
            SelectionBoundsFollow();
            CanvasEdited(canvas, wasModified);
            return true;
        }
        case EventType::Pointer: {
            if (!painting || gAppState.canvasViews[stroke.view].window != event.pointer.window) {
                return false;
            }
            if (auto point = CanvasPointUnderPointer(stroke.view, event.pointer.pressure)) {
                if (gAppState.strokeSelectPlane.valid) {
                    double curP = 0.0;
                    double curQ = 0.0;
                    if (PerspectivePlaneUnproject(gAppState.strokeSelectPlane, point->x, point->y, curP, curQ)) {
                        if (HasAnyFlag(gAppState.keyMods, KeyMod::Shift)) {
                            const double side = std::max(std::abs(curP), std::abs(curQ));
                            curP = std::copysign(side, curP);
                            curQ = std::copysign(side, curQ);
                        }
                        std::array<std::pair<double, double>, 4> corners{};
                        const bool ok =
                            PerspectivePlaneProject(gAppState.strokeSelectPlane, 0.0, 0.0, corners[0].first,
                                                    corners[0].second)
                            && PerspectivePlaneProject(gAppState.strokeSelectPlane, curP, 0.0, corners[1].first,
                                                       corners[1].second)
                            && PerspectivePlaneProject(gAppState.strokeSelectPlane, curP, curQ, corners[2].first,
                                                       corners[2].second)
                            && PerspectivePlaneProject(gAppState.strokeSelectPlane, 0.0, curQ, corners[3].first,
                                                       corners[3].second);
                        if (ok) {
                            const bool wasModified = gAppState.canvases[stroke.canvas].modified;
                            StrokeQuadTo(corners);
                            SelectionBoundsFollow();
                            CanvasEdited(stroke.canvas, wasModified);
                        }
                    }
                    return true;
                }
                if (gAppState.strokeRulerId != 0) {
                    if (gAppState.strokePerspectivePending) {
                        const CanvasViewState& viewState = gAppState.canvasViews[stroke.view];
                        const double zoom = std::max(static_cast<double>(std::abs(viewState.viewport.zoomX)), 1e-6);
                        const double distDips =
                            std::hypot(point->x - gAppState.strokeKnotX, point->y - gAppState.strokeKnotY) * zoom;
                        if (distDips >= kPerspectiveDeadzoneDips) {
                            const CanvasState& canvasState = gAppState.canvases[stroke.canvas];
                            if (const Ruler* persp = RulerFind(canvasState.rulers, gAppState.strokeRulerId);
                                persp && persp->kind == RulerKind::Perspective) {
                                gAppState.strokePerspectiveAxis =
                                    PerspectivePickAxis(persp->perspective, gAppState.strokeKnotX,
                                                        gAppState.strokeKnotY, point->x, point->y);
                            }
                            gAppState.strokePerspectivePending = false;
                        }
                    }
                    const RulerSnap snap =
                        AppRulerSnapForView(stroke.view, point->x, point->y, gAppState.strokeRulerId);
                    if (snap.snapped) {
                        point->x = snap.x;
                        point->y = snap.y;
                    }
                }
                const bool wasModified = gAppState.canvases[stroke.canvas].modified;
                StrokeTo(*point);
                SelectionBoundsFollow();
                CanvasEdited(stroke.canvas, wasModified);
            }
            return true;
        }
        case EventType::WindowFocus:
            if (painting && !event.windowFocus.focused) {
                const bool wasModified = gAppState.canvases[stroke.canvas].modified;
                StrokeEnd();
                gAppState.strokeRulerId = 0;
                gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
                gAppState.strokePerspectivePending = false;
                gAppState.strokeSelectPlane = {};
                CanvasEdited(stroke.canvas, wasModified);
            }
            return false;
        default:
            return false;
    }
}

// window.new: another window showing the focused view's canvas from the same viewport, or a new canvas without one.
[[nodiscard]] Result<void> WindowNewFrom(Window window) noexcept {
    ZoneScopedN("WindowNewFrom");
    const auto created = WindowCreate(WindowCreateInfo{.title = MIDORI_NAME});
    if (!created) {
        MIDORI_LOG_ERROR("WindowCreate failed: {}", ErrorMessage(created.error()));
        return std::unexpected(created.error());
    }
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return AppCanvasNew(*created);
    }
    const CanvasViewState& from = gAppState.canvasViews[view];
    if (ViewTabAdd(*created, 0, from.canvas, from.viewport) == kCanvasViewInvalid) {
        return std::unexpected(Error::CanvasViewLimitReached);
    }
    return {};
}

// view.splitRight and view.splitDown: the focused pane becomes two, the old one first, the new one showing its canvas
// again from the same viewport, focused.
void ViewSplit(Window window, LayoutSplit split) noexcept {
    const CanvasView view = WindowCanvasView(window);
    WindowLayout& layout = gAppState.layouts[window];
    if (view == kCanvasViewInvalid || layout.count + 2 > kLayoutNodesMax) {
        return;
    }
    const std::uint8_t pane = layout.focused;
    const auto kept = layout.count;
    const auto added = static_cast<std::uint8_t>(layout.count + 1);
    layout.count = static_cast<std::uint8_t>(layout.count + 2);
    layout.nodes[kept] = layout.nodes[pane];
    layout.nodes[added] = LayoutNode{};
    layout.nodes[pane] = LayoutNode{.share = 0.5f, .first = kept, .second = added, .split = split};
    for (CanvasViewState& other : gAppState.canvasViews) {
        if (other.id != kCanvasViewInvalid && other.window == window && other.pane == pane) {
            other.pane = kept;
        }
    }
    layout.focused = kept;
    const CanvasViewState& from = gAppState.canvasViews[view];
    if (ViewTabAdd(window, added, from.canvas, from.viewport) == kCanvasViewInvalid) {
        LayoutPaneCollapse(window, added);
    }
}

// view.nextTab and view.previousTab, wrapping around.
void ViewTabStep(Window window, int step) noexcept {
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return;
    }
    std::array<CanvasView, kCanvasViewMax> tabs{};
    const auto count = static_cast<int>(AppPaneTabs(window, gAppState.layouts[window].focused, tabs));
    const int at = gAppState.canvasViews[view].tab;
    ViewActivate(tabs[static_cast<std::size_t>((((at + step) % count) + count) % count)]);
}

[[nodiscard]] Result<void> ActionRun(Window window, ActionId action, std::uint32_t arg) noexcept {
    ZoneScopedN("ActionRun");
    AppState& app = gAppState;
    std::erase(app.recentActions, action);
    app.recentActions.insert(app.recentActions.begin(), action);
    if (app.recentActions.size() > kRecentActionsMax) {
        app.recentActions.pop_back();
    }
    switch (action) {
        case ActionId::AppQuit:
            return AppQuit();
        case ActionId::AppSearch:
            if (window < kWindowMax) {
                gUiState.searchShown[window] = true;
                gUiState.searchQuery[window] = {};
                gUiState.searchSelected[window] = 0;
                gUiState.searchFocus[window] = true;
            }
            return {};
        case ActionId::CanvasNew:
            return AppCanvasNew(window);
        case ActionId::CanvasOpen:
            return AppCanvasOpen(window);
        case ActionId::CanvasSave:
            return AppCanvasSave(window);
        case ActionId::CanvasSaveAs:
            return AppCanvasSaveAs(window);
        case ActionId::CanvasExport:
            AppExport(window);
            return {};
        case ActionId::ExportZoneNew:
            AppExportZoneNew(window, false);
            return {};
        case ActionId::ExportZoneExport:
            AppExportZoneExport(window, arg);
            return {};
        case ActionId::ExportZoneExportSelected:
            AppExportZoneExportSelected(window);
            return {};
        case ActionId::ExportZoneBrowse:
            AppExportZoneBrowse(window, arg);
            return {};
        case ActionId::ExportZoneDelete:
            AppExportZoneDelete(window, arg);
            return {};
        case ActionId::ExportZoneFocus:
            AppExportZoneFocus(window, arg);
            return {};
        case ActionId::ExportZoneDuplicate:
            AppExportZoneDuplicate(window, arg);
            return {};
        case ActionId::RulerSnapToggle:
            AppRulerSnapToggle(window);
            return {};
        case ActionId::RulerSymmetryToggle:
            AppRulerSymmetryToggle(window);
            return {};
        case ActionId::RulerDelete:
            AppRulerDelete(window, arg);
            return {};
        case ActionId::RulerClear:
            AppRulerClear(window);
            return {};
        case ActionId::RulerToggleEnabled:
            AppRulerToggleEnabled(window, arg);
            return {};
        case ActionId::RulerAxisPrevious:
            AppRulerPerspectiveCycleAxis(window, -1);
            return {};
        case ActionId::RulerAxisNext:
            AppRulerPerspectiveCycleAxis(window, 1);
            return {};
        case ActionId::DebugBenchmark:
            AppBenchmarkStart(window);
            return {};
        case ActionId::HistoryUndo:
            // Undoing a transform or color adjust in progress cancels it.
            if (AppTransforming()) {
                AppTransformEnd(false);
                return {};
            }
            if (AppColorAdjusting()) {
                AppColorAdjustEnd(false);
                return {};
            }
            if (ToolCurrent(gAppState.tools).target == ToolTarget::Ruler) {
                AppRulerUndo(window);
                return {};
            }
            return AppUndo(window);
        case ActionId::HistoryRedo:
            if (ToolCurrent(gAppState.tools).target == ToolTarget::Ruler) {
                AppRulerRedo(window);
                return {};
            }
            return AppRedo(window);
        case ActionId::WindowFullscreen:
            return AppToggleFullscreen(window);
        case ActionId::UiToggle:
            if (window < kWindowMax) {
                gUiState.hidden[window] = !gUiState.hidden[window];
            }
            return {};
        case ActionId::BrushRadius:
            BrushAdjustBegin(window, BrushAdjustMode::Radius);
            return {};
        case ActionId::BrushOpacity:
            BrushAdjustBegin(window, BrushAdjustMode::Opacity);
            return {};
        case ActionId::BrushHardness:
            BrushAdjustBegin(window, BrushAdjustMode::Hardness);
            return {};
        case ActionId::BrushSmaller:
        case ActionId::BrushLarger:
            BrushSizeStep(action == ActionId::BrushLarger);
            return {};
        case ActionId::BrushOpacitySet:
            BrushOpacitySet(arg);
            return {};
        case ActionId::ViewZoomIn:
        case ActionId::ViewZoomOut:
        case ActionId::ViewZoomActual:
            ViewZoom(window, action);
            return {};
        case ActionId::LayerNew:
            AppLayerNew(window, false);
            return {};
        case ActionId::LayerNewFolder:
            AppLayerNew(window, true);
            return {};
        case ActionId::LayerDelete:
            AppLayerDelete(window);
            return {};
        case ActionId::LayerMerge:
            AppLayerMerge(window);
            return {};
        case ActionId::LayerSelectAbove:
        case ActionId::LayerSelectBelow:
            AppLayerSelect(window, action == ActionId::LayerSelectAbove);
            return {};
        case ActionId::LayerMoveUp:
        case ActionId::LayerMoveDown:
            AppLayerMove(window, action == ActionId::LayerMoveUp);
            return {};
        case ActionId::LayerToggleHidden:
            AppLayerToggleHidden(window);
            return {};
        case ActionId::LayerToggleLocked:
            AppLayerToggleLocked(window);
            return {};
        case ActionId::LayerBlendNext:
        case ActionId::LayerBlendPrevious:
            AppLayerBlendModeCycle(window, action == ActionId::LayerBlendNext);
            return {};
        case ActionId::LayerOpacity:
            BrushAdjustBegin(window, BrushAdjustMode::LayerOpacity);
            return {};
        case ActionId::ViewNavigate:
            app.spaceDown = true;
            return {};
        case ActionId::ViewReset:
            ViewReset(window);
            return {};
        case ActionId::ViewFlipHorizontal:
        case ActionId::ViewFlipVertical:
            ViewFlip(window, action == ActionId::ViewFlipVertical);
            return {};
        case ActionId::ViewBack:
        case ActionId::ViewForward:
            ViewStep(window, action == ActionId::ViewForward);
            return {};
        case ActionId::LayerActivate:
            if (CanvasState* canvas = WindowCanvas(window);
                canvas && arg < kLayerMax && canvas->layerHeights[arg] != kLayerInvalid
                && !HasAnyFlag(canvas->layers[arg].flags, LayerFlags::Internal)) {
                canvas->activeLayer = static_cast<Layer>(arg);
                canvas->selectedLayers.assign(1, canvas->activeLayer);
            }
            return {};
        case ActionId::CanvasOpenRecent:
            return AppCanvasOpenRecent(window, arg);
        case ActionId::CanvasRecentClear:
            app.recentFiles.clear();
            return {};
        case ActionId::PanelSettings:
        case ActionId::PanelView:
        case ActionId::PanelTool:
        case ActionId::PanelToolbar:
        case ActionId::PanelTools:
        case ActionId::PanelLayers:
        case ActionId::PanelTags:
        case ActionId::PanelExportZones:
        case ActionId::PanelColor:
        case ActionId::PanelHelp:
        case ActionId::PanelMenuBar:
        case ActionId::DebugTileAtlas:
        case ActionId::DebugTileCells:
        case ActionId::DebugStatistics:
        case ActionId::DebugImGuiMetrics:
            if (window < kWindowMax) {
                bool& shown = action == ActionId::PanelSettings     ? gUiState.settingsShown[window]
                            : action == ActionId::PanelView         ? gUiState.viewShown[window]
                            : action == ActionId::PanelTool         ? gUiState.toolShown[window]
                            : action == ActionId::PanelToolbar      ? gUiState.toolbarShown[window]
                            : action == ActionId::PanelTools        ? gUiState.toolsShown[window]
                            : action == ActionId::PanelLayers       ? gUiState.layersShown[window]
                            : action == ActionId::PanelTags         ? gUiState.tagsShown[window]
                            : action == ActionId::PanelExportZones  ? gUiState.exportZonesShown[window]
                            : action == ActionId::PanelColor        ? gUiState.colorShown[window]
                            : action == ActionId::PanelHelp         ? gUiState.helpShown[window]
                            : action == ActionId::PanelMenuBar      ? gUiState.menuBarShown[window]
                            : action == ActionId::DebugTileAtlas    ? gUiState.tileAtlasShown[window]
                            : action == ActionId::DebugStatistics   ? gUiState.statisticsShown[window]
                            : action == ActionId::DebugImGuiMetrics ? gUiState.imguiMetricsShown[window]
                                                                    : gUiState.tileCellsShown[window];
                shown = !shown;
            }
            return {};
        case ActionId::SettingsLanguage:
            if (arg == 0) {
                app.language.clear();
                TextLoad(PlatformLanguage());
            } else if (const auto language = std::ranges::find(kLanguages, arg, &LanguageInfo::id);
                       language != kLanguages.end()) {
                app.language = language->code;
                TextLoad(app.language);
            }
            return {};
        case ActionId::SettingsCanvasFilter:
            if (arg < std::to_underlying(CanvasFilter::Count_)) {
                app.canvasFilter = static_cast<CanvasFilter>(arg);
            }
            return {};
        case ActionId::ToolSelect:
            ToolPick(app.tools, arg);
            return {};
        case ActionId::ToolbarSlot:
            ToolbarSlotPress(app.tools, arg);
            return {};
        case ActionId::ToolDuplicate:
            ToolDuplicate(app.tools, arg);
            return {};
        case ActionId::ToolDelete:
            ToolDelete(app.tools, arg);
            return {};
        case ActionId::SelectionOp:
            if (arg < std::to_underlying(SelectionOp::Count_)) {
                ToolCurrent(app.tools).selectionOp = static_cast<SelectionOp>(arg);
            }
            return {};
        case ActionId::SelectionTransform:
            // One begun with Ctrl held then lasts until applied.
            if (AppTransforming()) {
                app.transform.held = false;
                return {};
            }
            return AppTransformMode(window);
        case ActionId::SelectionColorAdjust:
            return AppColorAdjustMode(window, ColorAdjustMode::ColorTweak);
        case ActionId::SelectionLevels:
            return AppColorAdjustMode(window, ColorAdjustMode::Levels);
        case ActionId::TransformApply:
        case ActionId::TransformCancel:
            if (AppColorAdjusting()) {
                AppColorAdjustEnd(action == ActionId::TransformApply);
                return {};
            }
            AppTransformEnd(action == ActionId::TransformApply);
            return {};
        case ActionId::TagSelect:
        case ActionId::TagToggle:
            if (CanvasState* canvas = WindowCanvas(window); canvas && arg < kTagMax) {
                const std::uint64_t bit = std::uint64_t{1} << arg;
                canvas->tagsSelected = action == ActionId::TagSelect ? bit : canvas->tagsSelected ^ bit;
                TagSelectedIslandsBuild(*canvas);
                TagIslandShow(window, 0);
            }
            return {};
        case ActionId::TagNext:
        case ActionId::TagPrevious:
            TagIslandShow(window, action == ActionId::TagNext ? 1 : -1);
            return {};
        case ActionId::SelectionClear:
            SelectionClear(window);
            return {};
        case ActionId::EditPaste:
            AppPaste(window);
            return {};
        case ActionId::EditCopy:
        case ActionId::EditCut:
            AppCopy(window, action == ActionId::EditCut);
            return {};
        case ActionId::SelectionDelete:
            SelectionDelete(window);
            return {};
        case ActionId::BrushOpen:
            return AppBrushOpen(window);
        case ActionId::BrushBuiltIn:
            BrushShaderSet({});
            return {};
        case ActionId::BrushReload:
            BrushShaderReload(ToolCurrent(app.tools).shader);
            return {};
        case ActionId::ColorNext:
        case ActionId::ColorPrevious: {
            const auto count = static_cast<std::uint32_t>(app.tools.colors.size());
            app.tools.colorSlot = (app.tools.colorSlot + (action == ActionId::ColorNext ? 1U : count - 1U)) % count;
            return {};
        }
        case ActionId::ToolEyedropper:
            // Read through KeymapHeld while its keys are down, see AppEyedropperActive.
            return {};
        case ActionId::TagDelete:
            AppTagDelete(window, arg);
            return {};
        case ActionId::WindowNew:
            return WindowNewFrom(window);
        case ActionId::ViewDuplicate:
            if (const CanvasView view = WindowCanvasView(window); view != kCanvasViewInvalid) {
                const CanvasViewState& from = app.canvasViews[view];
                if (ViewTabAdd(window, app.layouts[window].focused, from.canvas, from.viewport) == kCanvasViewInvalid) {
                    return std::unexpected(Error::CanvasViewLimitReached);
                }
            }
            return {};
        case ActionId::ViewSplitRight:
        case ActionId::ViewSplitDown:
            ViewSplit(window, action == ActionId::ViewSplitRight ? LayoutSplit::Columns : LayoutSplit::Rows);
            return {};
        case ActionId::ViewClose:
            // The save dialog's message loop may have closed the window meanwhile.
            if (const CanvasView view = WindowCanvasView(window);
                view != kCanvasViewInvalid && CanvasViewReleaseConfirmed(view) && app.canvasViews[view].id == view) {
                CanvasViewDetach(view);
            }
            return {};
        case ActionId::ViewNextTab:
        case ActionId::ViewPreviousTab:
            ViewTabStep(window, action == ActionId::ViewNextTab ? 1 : -1);
            return {};
        case ActionId::ViewActivate:
            if (arg < kCanvasViewMax && app.canvasViews[arg].id != kCanvasViewInvalid
                && app.canvasViews[arg].window == window) {
                ViewActivate(static_cast<CanvasView>(arg));
            }
            return {};
        case ActionId::BrushTexture:
            return arg < kMdslTexturesMax ? AppBrushTextureOpen(window, arg) : Result<void>{};
        case ActionId::BrushExample:
            if (arg < gAppState.brushExamples.size()) {
                BrushShaderSet(gAppState.brushExamples[arg]);
            }
            return {};
        case ActionId::Count_:
            break;
    }
    return {};
}

// A Hold action lets go once the last key of its binding is up.
void ActionEnd(ActionId action) noexcept {
    if (action == ActionId::ViewNavigate) {
        gAppState.spaceDown = false;
        if (gAppState.navigate.button == Button::Left) {
            NavigateEnd();
        }
    }
}

// Releases reach the keymap even when the UI wants the keyboard, so a Hold action never sticks.
[[nodiscard]] Result<void> KeyDispatch(const KeyEvent& key, bool uiWants) noexcept {
    ZoneScopedN("KeyDispatch");
    AppState& app = gAppState;
    KeymapState& keymap = app.keymap;
    const auto lastKey = [&](std::int32_t binding) {
        const KeyBinding& b = keymap.bindings[static_cast<std::size_t>(binding)];
        return b.chords[b.length - 1].key;
    };
    if (key.key < Key::Count_) {
        keymap.down[std::to_underlying(key.key)] = key.inputState != InputState::Release;
    }
    if (key.inputState == InputState::Release) {
        if (keymap.holding >= 0 && lastKey(keymap.holding) == key.key) {
            ActionEnd(keymap.bindings[static_cast<std::size_t>(keymap.holding)].action);
            keymap.holding = -1;
        }
        if (keymap.repeating >= 0 && lastKey(keymap.repeating) == key.key) {
            keymap.repeating = -1;
        }
        return {};
    }
    if (uiWants || key.key >= Key::LeftShift) {
        return {};
    }
    if (key.inputState == InputState::Hold) {
        if (keymap.repeating < 0 || lastKey(keymap.repeating) != key.key) {
            return {};
        }
        const KeyBinding& binding = keymap.bindings[static_cast<std::size_t>(keymap.repeating)];
        return ActionRun(key.window, binding.action, binding.arg);
    }

    keymap.repeating = -1;
    ActionContext context = ActionContext::Global;
    if (app.spaceDown) {
        context = ActionContext::Navigate;
    } else if (WindowCanvasView(key.window) != kCanvasViewInvalid) {
        context = ActionContext::Canvas;
    }
    const std::int32_t index = KeymapPress(keymap, KeyChord{.key = key.key, .mods = key.keyMods}, context);
    if (index < 0) {
        return {};
    }
    const KeyBinding& binding = keymap.bindings[static_cast<std::size_t>(index)];
    switch (binding.trigger) {
        case ActionKind::Hold:
            // Read through KeymapHeld while its keys are down.
            if (kActions[std::to_underlying(binding.action)].kind != ActionKind::Hold) {
                return {};
            }
            keymap.holding = index;
            break;
        case ActionKind::Repeat:
            keymap.repeating = index;
            break;
        case ActionKind::Press:
            break;
    }
    // A key pressed with Ctrl still held after a transform it began applies it first, unless it undoes it.
    if (AppTransforming() && app.transform.held && app.transform.drag == TransformDrag::None
        && binding.action != ActionId::HistoryUndo && binding.action != ActionId::TransformCancel
        && binding.action != ActionId::SelectionTransform && binding.action != ActionId::ViewNavigate) {
        AppTransformEnd(true);
    }
    return ActionRun(key.window, binding.action, binding.arg);
}

// What an update leaves for the next ones, which present until it is done: a stroke the GPU has not recorded, undo
// steps and transfers in flight, a merge, the GPU work the next submit records, or streaming that ran out of budget.
[[nodiscard]] bool AppBusy(bool streaming) noexcept {
    const AppState& app = gAppState;
    const StrokeState& stroke = app.stroke;
    if (streaming || GraphicsTileAtlasPending() || GraphicsSelectionAtlasPending() || app.paste.canvas != kCanvasInvalid
        || app.exporting.canvas != kCanvasInvalid
        || !app.exportQueue.empty() || !app.historyPool.ops.empty()
        || app.historyPool.spill.stage != HistorySpillStage::Idle
        || std::ranges::any_of(app.tools.shaders,
                               [](const ToolShader& shader) { return shader.compiling || shader.ready; })
        || (stroke.canvas != kCanvasInvalid
            && (stroke.ended || stroke.transformDirty || std::ranges::any_of(stroke.tiles, StrokeTilePending)))) {
        return true;
    }
    const auto inFlight = [](const TileSlot& slot) {
        return slot.state != TileSlotState::Free;
    };
    if (std::ranges::any_of(app.transfers.uploads, inFlight)
        || std::ranges::any_of(app.transfers.downloads, inFlight)) {
        return true;
    }
    return std::ranges::any_of(app.canvases, [](const CanvasState& canvas) {
        return canvas.id != kCanvasInvalid
            && (canvas.history.pending != 0 || canvas.merge.result != kLayerInvalid || !canvas.creates.empty()
                || !canvas.mipBuilds.empty() || !canvas.composites.empty());
    });
}

// Where autosaves go, in the app's folder under PlatformUserSettingsPath.
[[nodiscard]] Result<std::filesystem::path> RecoveryFolder() noexcept {
    const auto settings = PlatformUserSettingsPath();
    if (!settings) {
        return std::unexpected(settings.error());
    }
    return *settings / MIDORI_NAME / "recovery";
}

// Every kAutosaveInterval after a key or button, each modified canvas is written whole into the recovery folder, for
// the next launch to offer back after a crash. Waits for a stroke, paste, drag or adjust to end.
void Autosave() noexcept {
    ZoneScopedN("Autosave");
    AppState& app = gAppState;
    const auto now = std::chrono::steady_clock::now();
    if (!app.autosaveInput || now - app.autosaveTime < kAutosaveInterval || app.modal
        || (app.stroke.canvas != kCanvasInvalid && !app.stroke.ended) || app.paste.canvas != kCanvasInvalid
        || app.navigate.mode != NavigateMode::None || app.brushAdjust.mode != BrushAdjustMode::None
        || app.exportZoneDrag.mode != ExportZoneDragMode::None || app.rulerDrag.mode != RulerDragMode::None) {
        return;
    }
    app.autosaveTime = now;
    app.autosaveInput = false;
    const auto folder = RecoveryFolder();
    std::error_code ec;
    if (folder) {
        std::filesystem::create_directories(*folder, ec);
    }
    if (!folder || ec) {
        MIDORI_LOG_ERROR("Autosave: no recovery folder");
        return;
    }
    for (CanvasState& canvas : app.canvases) {
        if (canvas.id == kCanvasInvalid || !canvas.modified) {
            continue;
        }
        // One file per canvas, named apart from those an earlier run left.
        std::filesystem::path backup = canvas.backup;
        if (backup.empty()) {
            const auto stamp = std::chrono::system_clock::now().time_since_epoch() / std::chrono::milliseconds(1);
            backup = *folder / std::format("{}-{}.{}", stamp, canvas.id, kCanvasExtension);
        }
        if (const auto res = CanvasBackup(canvas.id, backup); !res) {
            MIDORI_LOG_WARN("Autosave of {} failed: {}", CanvasName(canvas), ErrorMessage(res.error()));
            app.autosaveInput = true;
            continue;
        }
        canvas.backup = std::move(backup);
    }
}

// An autosave a crash left, and the file it was made from: empty for a canvas never saved.
struct RecoveredFile {
    std::filesystem::path backup;
    std::filesystem::path path;
};

// Asks whether to bring back the autosaves a crash left: Yes returns them, No deletes them, Cancel keeps them for the
// next launch. What an interrupted autosave left is deleted.
[[nodiscard]] std::vector<RecoveredFile> RecoveryAsk() noexcept {
    ZoneScopedN("RecoveryAsk");
    std::vector<RecoveredFile> found;
    const auto folder = RecoveryFolder();
    if (!folder) {
        return found;
    }
    std::error_code ec;
    for (std::filesystem::directory_iterator it(*folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::path& path = it->path();
        if (path.extension() == ".txt") {
            continue;
        }
        if (path.extension() != std::filesystem::path(".").concat(kCanvasExtension)) {
            std::error_code removed;
            std::filesystem::remove(path, removed);
            continue;
        }
        std::ifstream note(CanvasBackupNote(path), std::ios::binary);
        const std::string utf8((std::istreambuf_iterator<char>(note)), std::istreambuf_iterator<char>());
        found.push_back(RecoveredFile{.backup = path, .path = std::u8string(utf8.begin(), utf8.end())});
    }
    if (found.empty()) {
        return found;
    }
    std::ranges::sort(found, {}, &RecoveredFile::backup);
    const std::string instruction = TextFormat(Text::AskRecover, static_cast<unsigned>(found.size()));
    gAppState.modal = true;
    const DialogChoice choice = DialogAsk(DialogAskInfo{
        .title = MIDORI_NAME,
        .instruction = instruction,
        .content = TextGet(Text::AskRecoverContent),
        .yes = TextGet(Text::AskRecoverYes),
        .no = TextGet(Text::AskRecoverNo),
        .window = kWindowInvalid,
    });
    gAppState.modal = false;
    if (choice == DialogChoice::No) {
        for (const RecoveredFile& file : found) {
            CanvasBackupRemove(file.backup);
        }
    }
    if (choice != DialogChoice::Yes) {
        found.clear();
    }
    return found;
}

// An autosave as a tab of `window`, modified, its file only suggested when saving. One that fails to show stays in the
// recovery folder.
void RecoveredOpen(Window window, const RecoveredFile& file) noexcept {
    ZoneScopedN("RecoveredOpen");
    const auto canvas = CanvasOpen(file.backup);
    if (!canvas) {
        AppError(window, TextFormat(Text::ErrorOpen, PathUtf8(file.backup.filename()).c_str()), canvas.error());
        return;
    }
    CanvasState& state = gAppState.canvases[*canvas];
    state.path = file.path;
    state.modified = true;
    state.history.savedCurrent = -1;
    if (const auto shown = WindowShowCanvas(window, *canvas); !shown) {
        AppError(window, TextFormat(Text::ErrorOpen, PathUtf8(file.backup.filename()).c_str()), shown.error());
        return;
    }
    state.recovered = file.backup;
    CanvasTitlesUpdate(*canvas);
}

} // namespace

Result<void> AppInit(AppInitInfo initInfo) noexcept {
    ZoneScopedN("AppInit");
    static_cast<void>(ArenaInit(gFrameArena));
    MIDORI_LOG_INFO("{} v{} {}-{} {}", MIDORI_NAME, MIDORI_VERSION_STRING, MIDORI_COMPILER, MIDORI_ARCHITECTURE,
                    MIDORI_PROFILE);

    // The built-in shader, whose params tools.json reads those of tools without a file of their own by.
    const auto builtIn = MdslTranslate(round_mdsl);
    MIDORI_ASSERT_ALWAYS(builtIn.has_value(), "round.mdsl: {}", builtIn ? "" : builtIn.error().message);
    gAppState.tools = ToolsLoad(*builtIn);

    // Before any window opens: new windows show the panels the preferences keep.
    if (const auto preferences = PreferencesLoad()) {
        gAppState.tools.colors = preferences->colors;
        gAppState.tools.colorSlot = preferences->colorSlot;
        gAppState.tools.recentColors = preferences->recentColors;
        gUiState.preferences = preferences->ui;
        gAppState.windowPlacement = preferences->window;
        gAppState.canvasFilter = preferences->canvasFilter;
        gAppState.tileLodBias = preferences->tileLodBias;
        gAppState.vramBudgetMb = preferences->vramBudgetMb;
        gAppState.diskCacheBudgetMb = preferences->diskCacheBudgetMb;
        gAppState.historyVramBudgetMb = preferences->historyVramBudgetMb;
        gAppState.historyDiskBudgetMb = preferences->historyDiskBudgetMb;
        gAppState.tileTransferSlots = preferences->tileTransferSlots;
        gAppState.tileUploadsPerFrame = preferences->tileUploadsPerFrame;
        gAppState.transfers.count = preferences->tileTransferSlots;
        gAppState.transparentWindow = preferences->transparentWindow;
        gAppState.transparentWindowActive = preferences->transparentWindow;
        gAppState.vsync = preferences->vsync;
        gAppState.maxFps = preferences->maxFps;
        gAppState.zoomDefault = preferences->zoomDefault;
        gAppState.zoomDefaultTargetDpi = preferences->zoomDefaultTargetDpi;
        gAppState.zoomMin = preferences->zoomMin;
        gAppState.zoomMax = preferences->zoomMax;
        gAppState.canvasDpi = preferences->canvasDpi;
        gAppState.displayPpi = preferences->displayPpi;
        gAppState.recentFiles = preferences->recentFiles;
        gAppState.openFiles = preferences->openFiles;
        gAppState.reopenFiles = preferences->reopenFiles;
        gAppState.language = preferences->language;
    } else {
        MIDORI_LOG_WARN("preferences not loaded, defaults used: {}", ErrorMessage(preferences.error()));
    }
    TextLoad(gAppState.language.empty() ? PlatformLanguage() : gAppState.language);
    KeymapLoad(gAppState.keymap);
    UiFontsLoad();

    if (const auto folder = PlatformExecutableFolder()) {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(*folder / "brushes", ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() == ".mdsl") {
                gAppState.brushExamples.push_back(it->path());
            }
        }
        std::ranges::sort(gAppState.brushExamples);
    }

    // GraphicsInit created atlas 0 and selection atlas 0. Their clear pages are held by no tile.
    gAppState.atlas.count = 1;
    gAppState.atlas.used[kTileAtlasPageClear] = ~std::uint64_t{0};
    gAppState.atlas.pinned[kTileAtlasPageClear] = ~std::uint64_t{0};
    gAppState.selectionAtlas.count = 1;
    gAppState.selectionAtlas.used[0] =
        (std::uint64_t{1} << kSelectionPageClear) | (std::uint64_t{1} << kSelectionPageSolid);
    gAppState.selectionAtlas.pinned[0] =
        (std::uint64_t{1} << kSelectionPageClear) | (std::uint64_t{1} << kSelectionPageSolid);
    if (const std::uint64_t localBudget = GraphicsMemoryGet().localBudget; localBudget > 0) {
        gAppState.gpuVramMb = static_cast<std::uint32_t>(localBudget / (1024ull * 1024ull));
    }
    if (const std::uint64_t totalPhys = PlatformMemoryGet().totalPhysical; totalPhys > 0) {
        gAppState.systemRamMb = static_cast<std::uint32_t>(totalPhys / (1024ull * 1024ull));
    }
    if (const auto res = GraphicsTileTransfersInit(gAppState.transfers.count); !res) {
        return res;
    }
    AppVramBudgetApply();
    HistoryBudgetApply();
    JobsInit(JobsInitInfo{.execute = CanvasJobExecute, .readerCount = 0});

    CacheLeftoversRemove();
    gAppState.autosaveTime = std::chrono::steady_clock::now();
    const std::vector<RecoveredFile> recovered = RecoveryAsk();

    // Each file of the command line in its own window, else the files open at the last exit as their windows' tabs.
    // Gone files are skipped quietly: only the user's own choice of file is worth an error. A file recovered from its
    // autosave is not opened again from the older one on disk.
    std::vector<OpenFile> files;
    for (std::size_t i = 0; i < initInfo.files.size() && i < kWindowMax; ++i) {
        files.push_back(OpenFile{
            .path = initInfo.files[i], .viewport = {}, .tagsChecked = 0, .window = static_cast<std::uint8_t>(i)});
    }
    if (files.empty() && gAppState.reopenFiles && !initInfo.benchmark) {
        std::error_code ec;
        for (const OpenFile& file : gAppState.openFiles) {
            const bool isRecovered = std::ranges::any_of(recovered, [&](const RecoveredFile& r) {
                return !r.path.empty() && std::filesystem::equivalent(r.path, file.path, ec);
            });
            if (std::filesystem::is_regular_file(file.path, ec) && !isRecovered) {
                files.push_back(file);
            }
        }
    }
    gAppState.openFiles.clear();

    // A window left without a tab, its files failing to open or none given, gets a new canvas. The platform owns the
    // windows and destroys them in PlatformTerminate.
    Window window = kWindowInvalid;
    const auto ensureCanvas = [&window]() -> Result<void> {
        if (window == kWindowInvalid || WindowCanvasView(window) != kCanvasViewInvalid) {
            return {};
        }
        if (const auto res = AppCanvasNew(window); !res) {
            MIDORI_LOG_ERROR("AppCanvasNew failed: {}", ErrorMessage(res.error()));
            return res;
        }
        return {};
    };
    for (std::size_t i = 0; i < std::max<std::size_t>(files.size(), 1); ++i) {
        if (i == 0 || files[i].window != files[i - 1].window) {
            if (const auto res = ensureCanvas(); !res) {
                return res;
            }
            // The first where the last one was left, the others where the system puts them.
            WindowCreateInfo createInfo = i == 0 ? gAppState.windowPlacement : WindowCreateInfo{};
            createInfo.title = MIDORI_NAME;
            const auto created = WindowCreate(createInfo);
            if (!created) {
                MIDORI_LOG_ERROR("WindowCreate failed: {}", ErrorMessage(created.error()));
                // Files already shown keep the app running; without any window it cannot start.
                if (i == 0) {
                    return std::unexpected(created.error());
                }
                break;
            }
            window = *created;
        }
        if (i < files.size() && WindowOpenFile(window, files[i].path)) {
            if (CanvasState* canvas = WindowCanvas(window)) {
                canvas->tagsChecked = files[i].tagsChecked & canvas->tags;
            }
            if (const CanvasView view = WindowCanvasView(window); view != kCanvasViewInvalid) {
                gAppState.canvasViews[view].viewport = files[i].viewport;
            }
        }
    }
    for (const RecoveredFile& file : recovered) {
        RecoveredOpen(window, file);
    }
    if (const auto res = ensureCanvas(); !res) {
        return res;
    }
    if (initInfo.benchmark && window != kWindowInvalid) {
        gAppState.benchmark.outputPath = initInfo.benchmarkOut;
        gAppState.benchmark.exitOnComplete = initInfo.benchmarkExit;
        AppBenchmarkStart(window);
    }
    return {};
}

Result<void> AppEvent(Event event) noexcept {
    ZoneScopedN("AppEvent");
    // Only what keeps the windows consistent gets through while a dialog is up.
    if (gAppState.modal && event.type != EventType::WindowResize && event.type != EventType::WindowFocus
        && event.type != EventType::WindowDestroy) {
        return {};
    }
    if (event.type == EventType::Key || event.type == EventType::Button) {
        gAppState.autosaveInput = true;
    }
    if (event.type == EventType::Key) {
        gAppState.keyMods = event.key.keyMods;
    } else if (event.type == EventType::WindowFocus && !event.windowFocus.focused) {
        // Keys held are released without an event.
        gAppState.keyMods = KeyMod::None;
        gAppState.spaceDown = false;
        gAppState.pointerPressure = 0.0f;
        gAppState.pointerTiltX = 0.0f;
        gAppState.pointerTiltY = 0.0f;
        gAppState.viewStepView = kCanvasViewInvalid;
        gAppState.keymap.holding = -1;
        gAppState.keymap.repeating = -1;
        gAppState.keymap.pendingLength = 0;
        gAppState.keymap.down.reset();
    } else if (event.type == EventType::Pointer) {
        gAppState.pointerTime = event.pointer.time;
        gAppState.pointerX = event.pointer.posX;
        gAppState.pointerY = event.pointer.posY;
        gAppState.pointerPressure = event.pointer.pressure;
        gAppState.pointerTiltX = event.pointer.tiltX;
        gAppState.pointerTiltY = event.pointer.tiltY;
    }
    const bool uiWants = UiEvent(event);
    // A press over a pane focuses it first, so what the press starts acts on the view it shows. Not while a drag of any
    // kind goes on, whose release may come over another pane.
    if (event.type == EventType::Button && event.button.inputState == InputState::Press && !uiWants
        && event.button.window < kWindowMax && gAppState.navigate.mode == NavigateMode::None
        && gAppState.brushAdjust.mode == BrushAdjustMode::None
        && (gAppState.stroke.canvas == kCanvasInvalid || gAppState.stroke.ended) && !AppTransforming()
        && gAppState.eyedropper.view == kCanvasViewInvalid && gAppState.tagDrag.view == kCanvasViewInvalid
        && gAppState.exportZoneDrag.mode == ExportZoneDragMode::None
        && gAppState.rulerDrag.mode == RulerDragMode::None) {
        WindowLayout& layout = gAppState.layouts[event.button.window];
        const std::uint8_t pane = LayoutPaneAt(event.button.window, gAppState.pointerX, gAppState.pointerY);
        if (pane != layout.focused && layout.nodes[pane].active != kCanvasViewInvalid) {
            ViewActivate(layout.nodes[pane].active);
        }
    }
    if (BrushAdjust(event) || Navigate(event, uiWants) || TransformEvent(event, uiWants) || TagDrag(event, uiWants)
        || ExportZoneEvent(event, uiWants) || RulerEvent(event, uiWants) || Eyedropper(event, uiWants)
        || Paint(event, uiWants)) {
        return {};
    }
    if (event.type == EventType::Key) {
        MIDORI_LOG_TRACE("window {}: key {} state {} mods {:#04x}", event.key.window, std::to_underlying(event.key.key),
                         std::to_underlying(event.key.inputState), std::to_underlying(event.key.keyMods));
        return KeyDispatch(event.key, uiWants);
    }
    if (uiWants) {
        return {};
    }
    switch (event.type) {
        case EventType::WindowResize:
            MIDORI_LOG_TRACE("window {}: resize {}x{} scale {}", event.windowResize.window, event.windowResize.newWidth,
                             event.windowResize.newHeight, event.windowResize.dpiScale);
            break;
        case EventType::WindowFocus:
            MIDORI_LOG_TRACE("window {}: focus {}", event.windowFocus.window, event.windowFocus.focused);
            break;
        case EventType::WindowClose:
            // Closing the last window is an exit: only the files left open then are reopened.
            if (WindowOpenCount() == 1) {
                gAppState.openFiles.clear();
            }
            return AppWindowClose(event.windowClose.window);
        case EventType::WindowDestroy:
            if (const TagDragState& drag = gAppState.tagDrag;
                drag.view != kCanvasViewInvalid
                && gAppState.canvasViews[drag.view].window == event.windowDestroy.window) {
                gAppState.tagDrag = {};
            }
            if (const ExportZoneDragState& drag = gAppState.exportZoneDrag;
                drag.view != kCanvasViewInvalid
                && gAppState.canvasViews[drag.view].window == event.windowDestroy.window) {
                gAppState.exportZoneDrag = {};
            }
            if (const RulerDragState& drag = gAppState.rulerDrag;
                drag.view != kCanvasViewInvalid
                && gAppState.canvasViews[drag.view].window == event.windowDestroy.window) {
                gAppState.rulerDrag = {};
            }
            // The window owns its views.
            for (CanvasViewState& view : gAppState.canvasViews) {
                if (view.id != kCanvasViewInvalid && view.window == event.windowDestroy.window) {
                    CanvasViewDetach(view.id);
                }
            }
            if (event.windowDestroy.window < kWindowMax) {
                gAppState.layouts[event.windowDestroy.window] = {};
            }
            break;
        case EventType::Key:
            break;
        case EventType::Text:
            MIDORI_LOG_TRACE("window {}: text U+{:04X}", event.text.window,
                             static_cast<std::uint32_t>(event.text.codepoint));
            break;
        case EventType::Button:
            MIDORI_LOG_TRACE("window {}: device {} button {} state {}", event.button.window, event.button.device,
                             std::to_underlying(event.button.button), std::to_underlying(event.button.inputState));
            break;
        case EventType::Pointer:
            break;
        case EventType::Wheel:
            MIDORI_LOG_TRACE("window {}: device {} wheel {:.2f},{:.2f}", event.wheel.window, event.wheel.device,
                             event.wheel.deltaX, event.wheel.deltaY);
            break;
        case EventType::Unknown:
            break;
    }
    return {};
}

void AppWindowFrame(Window window) noexcept {
    ZoneScopedN("AppWindowFrame");
    AppLayoutUpdate(window);
    const CanvasView view = WindowCanvasView(window);
    Viewport* viewport = nullptr;
    Color::Srgb* backgroundColor = nullptr;
    if (view != kCanvasViewInvalid) {
        CanvasViewState& viewState = gAppState.canvasViews[view];
        viewport = &viewState.viewport;
        backgroundColor = &gAppState.canvases[viewState.canvas].backgroundColor;
    }
    const Viewport before = viewport ? *viewport : Viewport{};
    const bool wasModified =
        view != kCanvasViewInvalid && gAppState.canvases[gAppState.canvasViews[view].canvas].modified;
    UiWindowFrame(window, viewport, backgroundColor, gAppState.tools);
    // The layers window edits the canvas.
    if (view != kCanvasViewInvalid) {
        CanvasEdited(gAppState.canvasViews[view].canvas, wasModified);
    }
    // The view panel's flips and reset.
    if (viewport && !ViewportEqual(before, *viewport)) {
        NavigationPush(view, before);
    }
    gAppState.brushOutlines[window] = BrushOutline(window);
    if (const auto res = WindowSetCursor(window, AppCursor(window)); !res) {
        MIDORI_LOG_ERROR("WindowSetCursor failed: {}", ErrorMessage(res.error()));
    }
    if (UiWantsFrame(window) || gAppState.busy || gAppState.benchmark.phase != BenchmarkPhase::None
        || gAppState.benchmark.finishedDialog) {
        GraphicsWindowRequestFrame(window);
    }
}

void AppRequestFrames(bool streaming) noexcept {
    // Otherwise a window presents only after input, see UiWantsFrame, and sleeps in between. A benchmark keeps every
    // frame coming, but is no work: it waits for the rest to be done.
    gAppState.busy = AppBusy(streaming);
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    const auto dash = static_cast<std::uint8_t>((elapsed / kSelectionDashStep) & 7);
    const bool dashStepped = dash != std::exchange(gAppState.selectionDash, dash);
    const StrokeState& activeStroke = gAppState.stroke;
    const bool lassoActive =
        (activeStroke.canvas != kCanvasInvalid && !activeStroke.ended
         && (activeStroke.shape == StrokeShape::FillLasso || activeStroke.shape == StrokeShape::Lasso))
        || (gAppState.tagDrag.view != kCanvasViewInvalid && gAppState.tagDrag.shape == ToolShape::Lasso);
    for (const CanvasViewState& view : gAppState.canvasViews) {
        if (view.id == kCanvasViewInvalid) {
            continue;
        }
        const CanvasState& canvas = gAppState.canvases[view.canvas];
        const auto transformBox = AppTransformBox(view.window);
        const bool selectionShown = view.rect.width > 0 && view.rect.height > 0 && canvas.selection != kLayerInvalid
                                 && !SelectionEmpty(canvas.selectionBounds)
                                 && (!transformBox || transformBox->view != view.id);
        const bool viewLasso = lassoActive && view.rect.width > 0 && view.rect.height > 0;
        if (gAppState.busy || gAppState.benchmark.phase != BenchmarkPhase::None || gAppState.benchmark.finishedDialog
            || (dashStepped && (selectionShown || viewLasso))) {
            GraphicsWindowRequestFrame(view.window);
        }
    }
}

Result<void> AppUpdate() noexcept {
    ZoneScopedN("AppUpdate");
    ArenaReset(gFrameArena);
    // A limit changed in the settings may leave a view past it.
    for (CanvasViewState& view : gAppState.canvasViews) {
        if (view.id != kCanvasViewInvalid) {
            view.viewport = ViewportZoom(view.viewport, 1.0f, 1.0f, gAppState.zoomMin, gAppState.zoomMax);
        }
    }
    BrushShadersUpdate();
    PasteUpdate();
    BenchmarkUpdate();
    if (gAppState.eyedropper.view != kCanvasViewInvalid && gAppState.eyedropper.moved) {
        EyedropperSample();
    }
    Autosave();
    // A dialog an action opens may close windows, so each request checks its own.
    for (const ActionRequest& request : std::exchange(gAppState.actionRequests, {})) {
        if (!WindowGetState(request.window)) {
            continue;
        }
        if (const auto res = ActionRun(request.window, request.action, request.arg); !res) {
            return res;
        }
    }
    if (std::exchange(gAppState.debugClearDiskCache, false)) {
        CanvasCacheClear();
    }
    if (std::exchange(gAppState.debugClearTilePool, false)) {
        CanvasTilePoolClear();
    }
    AppRequestFrames(false);
    return {};
}

void AppRender() noexcept {
    ZoneScopedN("AppRender");
    TilesMarkVisible();
    ExportUpdate();
    StrokeUpdate();
    for (const CanvasState& canvas : gAppState.canvases) {
        if (canvas.id != kCanvasInvalid) {
            const bool wasModified = canvas.modified;
            HistoryUpdate(canvas.id);
            CanvasEdited(canvas.id, wasModified);
        }
    }
    const bool streaming = CanvasTilesStream();
    AppRequestFrames(streaming);
}

void AppVramBudgetApply() noexcept {
    std::uint32_t budgetMb = std::clamp(gAppState.vramBudgetMb, kVramBudgetMinMb, kVramBudgetMaxMb);
    if (gAppState.gpuVramMb >= kVramBudgetMinMb) {
        budgetMb = std::min(budgetMb, gAppState.gpuVramMb);
    }
    // ~15% to R8 selection atlases (16 MiB each, min 1), remainder to RGBA8 color atlases (~21.3 MiB each, min 2).
    const std::uint32_t selBudgetMb = std::max<std::uint32_t>((budgetMb * 15u) / 100u, 16u);
    const std::uint32_t selAtlases = std::clamp<std::uint32_t>(selBudgetMb / 16u, 1u, kSelectionAtlasMax);
    const std::uint32_t colorBudgetMb = budgetMb > selAtlases * 16u ? budgetMb - (selAtlases * 16u) : 64u;
    // Each color atlas is 64 * 256 * 256 * 4 * 4/3 bytes ~= 21.33 MiB (64/3 MiB).
    const std::uint32_t colorAtlases = std::clamp<std::uint32_t>((colorBudgetMb * 3u) / 64u, 2u, kTileAtlasMax);
    gAppState.selectionAtlas.limit = static_cast<SelectionAtlas>(selAtlases);
    gAppState.atlas.limit = static_cast<TileAtlas>(colorAtlases);
}

std::optional<std::uint32_t> AppWaitTimeoutMs() noexcept {
    const StrokeState& activeStroke = gAppState.stroke;
    const bool anyLasso =
        (activeStroke.canvas != kCanvasInvalid && !activeStroke.ended
         && (activeStroke.shape == StrokeShape::FillLasso || activeStroke.shape == StrokeShape::Lasso))
        || (gAppState.tagDrag.view != kCanvasViewInvalid && gAppState.tagDrag.shape == ToolShape::Lasso);
    const bool anySelection = anyLasso || std::ranges::any_of(gAppState.canvasViews, [](const CanvasViewState& view) {
        if (view.id == kCanvasViewInvalid || view.rect.width <= 0 || view.rect.height <= 0) {
            return false;
        }
        const CanvasState& canvas = gAppState.canvases[view.canvas];
        if (canvas.selection == kLayerInvalid || SelectionEmpty(canvas.selectionBounds)) {
            return false;
        }
        const auto transformBox = AppTransformBox(view.window);
        return !transformBox || transformBox->view != view.id;
    });
    if (!anySelection) {
        return std::nullopt;
    }
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    const auto steps = elapsed / kSelectionDashStep;
    const auto remaining = ((steps + 1) * kSelectionDashStep) - elapsed;
    const auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    return static_cast<std::uint32_t>(std::max<std::int64_t>(ms, 1));
}

// The windows still open are destroyed after this, by PlatformTerminate.
void AppTerminate() noexcept {
    ZoneScopedN("AppTerminate");
    // A brush being adjusted is kept as it is.
    for (Window window = 0; window < kWindowMax; ++window) {
        if (WindowGetState(window)) {
            WindowPlacementKeep(window);
            break;
        }
    }
    const Preferences preferences{
        .ui = gUiState.preferences,
        .window = gAppState.windowPlacement,
        .canvasFilter = gAppState.canvasFilter,
        .tileLodBias = gAppState.tileLodBias,
        .vramBudgetMb = gAppState.vramBudgetMb,
        .diskCacheBudgetMb = gAppState.diskCacheBudgetMb,
        .historyVramBudgetMb = gAppState.historyVramBudgetMb,
        .historyDiskBudgetMb = gAppState.historyDiskBudgetMb,
        .tileTransferSlots = gAppState.tileTransferSlots,
        .tileUploadsPerFrame = gAppState.tileUploadsPerFrame,
        .zoomDefault = gAppState.zoomDefault,
        .zoomDefaultTargetDpi = gAppState.zoomDefaultTargetDpi,
        .zoomMin = gAppState.zoomMin,
        .zoomMax = gAppState.zoomMax,
        .canvasDpi = gAppState.canvasDpi,
        .displayPpi = gAppState.displayPpi,
        .recentFiles = gAppState.recentFiles,
        .openFiles = gAppState.openFiles,
        .language = gAppState.language,
        .colors = gAppState.tools.colors,
        .recentColors = gAppState.tools.recentColors,
        .colorSlot = gAppState.tools.colorSlot,
        .reopenFiles = gAppState.reopenFiles,
        .transparentWindow = gAppState.transparentWindow,
        .vsync = gAppState.vsync,
        .maxFps = gAppState.maxFps,
    };
    if (const auto res = PreferencesSave(preferences); !res) {
        MIDORI_LOG_ERROR("PreferencesSave failed: {}", ErrorMessage(res.error()));
    }
    if (const auto res = ToolsSave(gAppState.tools); !res) {
        MIDORI_LOG_ERROR("ToolsSave failed: {}", ErrorMessage(res.error()));
    }
    gAppState.canvasViews = {};
    for (const CanvasState& canvas : gAppState.canvases) {
        if (canvas.id != kCanvasInvalid) {
            CanvasDestroy(canvas.id);
        }
    }
    HistoryPoolShutdown();
    JobsTerminate();
    ArenaDestroy(gFrameArena);
}

Result<void> AppCanvasNew(Window window) noexcept {
    ZoneScopedN("AppCanvasNew");
    const auto canvas = CanvasNew();
    if (!canvas) {
        AppError(window, TextGet(Text::ErrorCreate), canvas.error());
        return std::unexpected(canvas.error());
    }
    if (const auto shown = WindowShowCanvas(window, *canvas); !shown) {
        AppError(window, TextGet(Text::ErrorCreate), shown.error());
        return shown;
    }
    return {};
}

Result<void> AppCanvasOpenRecent(Window window, std::size_t index) noexcept {
    ZoneScopedN("AppCanvasOpenRecent");
    if (index >= gAppState.recentFiles.size()) {
        return {};
    }
    // Copied: opening reorders the list.
    const std::filesystem::path path = gAppState.recentFiles[index];
    const auto opened = WindowOpenFile(window, path);
    if (!opened) {
        std::erase(gAppState.recentFiles, path);
    }
    return opened;
}

Result<void> AppCanvasOpen(Window window) noexcept {
    ZoneScopedN("AppCanvasOpen");
    const auto path = AppFileDialog(window, false, {});
    if (!path) {
        return std::unexpected(path.error());
    }
    if (path->empty()) {
        return {};
    }
    return WindowOpenFile(window, *path);
}

Result<void> AppCanvasSave(Window window) noexcept {
    ZoneScopedN("AppCanvasSave");
    return WindowCanvasSave(window, false);
}

Result<void> AppCanvasSaveAs(Window window) noexcept {
    ZoneScopedN("AppCanvasSaveAs");
    return WindowCanvasSave(window, true);
}

Result<void> AppUndo(Window window) noexcept {
    ZoneScopedN("AppUndo");
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return {};
    }
    HistoryState& history = gAppState.canvases[gAppState.canvasViews[view].canvas].history;
    if (static_cast<std::int32_t>(history.current) + history.pending > 0) {
        if (history.pending == 0) {
            history.pendingFrame = gAppState.frame;
        }
        --history.pending;
    }
    return {};
}

Result<void> AppRedo(Window window) noexcept {
    ZoneScopedN("AppRedo");
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return {};
    }
    HistoryState& history = gAppState.canvases[gAppState.canvasViews[view].canvas].history;
    if (static_cast<std::int32_t>(history.current) + history.pending
        < static_cast<std::int32_t>(history.records.size())) {
        if (history.pending == 0) {
            history.pendingFrame = gAppState.frame;
        }
        ++history.pending;
    }
    return {};
}

void AppTagNew(Window window) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->tags == ~std::uint64_t{0}) {
        return;
    }
    const auto tag = static_cast<std::uint32_t>(std::countr_one(canvas->tags));
    const bool wasModified = canvas->modified;
    canvas->tags |= std::uint64_t{1} << tag;
    canvas->tagsChecked |= std::uint64_t{1} << tag;
    canvas->tagHues[tag] = TagHueDefault(tag);
    const std::string name = TextFormat(Text::TagName, static_cast<int>(tag + 1));
    canvas->tagNames[tag] = {};
    std::copy_n(name.begin(), std::min(name.size(), kTagNameLenMax - 1), canvas->tagNames[tag].begin());
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppTagRename(Window window, std::uint32_t tag, const char* name) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    const std::string_view text(name);
    // The file knows a tag by its name, so it is never empty.
    if (!canvas || tag >= kTagMax || (canvas->tags & (std::uint64_t{1} << tag)) == 0 || text.empty()
        || text == canvas->tagNames[tag].data()) {
        return;
    }
    const bool wasModified = canvas->modified;
    canvas->tagNames[tag] = {};
    std::copy_n(text.begin(), std::min(text.size(), kTagNameLenMax - 1), canvas->tagNames[tag].begin());
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppTagHue(Window window, std::uint32_t tag, float hue) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || tag >= kTagMax || (canvas->tags & (std::uint64_t{1} << tag)) == 0 || hue == canvas->tagHues[tag]) {
        return;
    }
    const bool wasModified = canvas->modified;
    canvas->tagHues[tag] = std::clamp(hue, 0.0f, 1.0f);
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppTagDelete(Window window, std::uint32_t tag) noexcept {
    const auto exists = [tag](const CanvasState* canvas) {
        return canvas && tag < kTagMax && (canvas->tags & (std::uint64_t{1} << tag)) != 0;
    };
    const CanvasState* asked = WindowCanvas(window);
    if (!exists(asked)) {
        return;
    }
    const std::string instruction = TextFormat(Text::AskTagDelete, asked->tagNames[tag].data());
    gAppState.modal = true;
    const DialogChoice choice = DialogAsk(DialogAskInfo{
        .title = MIDORI_NAME,
        .instruction = instruction,
        .content = TextGet(Text::AskTagDeleteContent),
        .yes = TextGet(Text::TagDelete),
        .no = {},
        .window = window,
    });
    gAppState.modal = false;
    // The dialog's message loop may have closed the window meanwhile.
    CanvasState* canvas = WindowCanvas(window);
    if (choice != DialogChoice::Yes || canvas != asked || !exists(canvas)) {
        return;
    }
    const std::uint64_t bit = std::uint64_t{1} << tag;
    const bool wasModified = canvas->modified;
    for (TagTile& tile : canvas->tagTiles) {
        tile.tags &= ~bit;
    }
    std::erase_if(canvas->tagTiles, [](const TagTile& tile) { return tile.tags == 0; });
    canvas->tags &= ~bit;
    canvas->tagsChecked &= ~bit;
    canvas->tagsSelected &= ~bit;
    canvas->tagNames[tag] = {};
    TagIslandsBuild(*canvas);
    for (int& renaming : gUiState.tagRenaming) {
        renaming = renaming == static_cast<int>(tag) ? -1 : renaming;
    }
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppTransformSetPlane(Window window, PerspectivePlane plane) noexcept {
    if (!AppTransforming() || WindowCanvasView(window) != gAppState.stroke.view) {
        return;
    }
    if (gAppState.transform.warpActive) {
        AppTransformToggleWarp(window);
    }
    TransformApplyPlane(plane);
}

void AppTransformToggleWarp(Window window) noexcept {
    if (!AppTransforming() || WindowCanvasView(window) != gAppState.stroke.view) {
        return;
    }
    AppState& app = gAppState;
    TransformState& transform = app.transform;
    CanvasState& canvas = app.canvases[app.stroke.canvas];
    if (!transform.warpActive) {
        const StrokeBezierWarp warp = app.stroke.warp.active
                                        ? app.stroke.warp
                                        : StrokeBezierWarpFromTransform(app.stroke.transform, app.stroke.selectionBefore);
        transform.warpActive = true;
        transform.warpPoint = -1;
        transform.warpStart = warp;
        StrokeWarpTo(warp);
        canvas.selectionBounds = StrokeBezierWarpBounds(warp);
    } else {
        transform.warpActive = false;
        transform.warpPoint = -1;
        StrokeTransformTo(app.stroke.transform);
        canvas.selectionBounds = StrokeTransformBounds(app.stroke.transform, app.stroke.selectionBefore);
    }
}

RulerSnap AppRulerSnapForView(CanvasView view, double x, double y, std::uint32_t lockedId) noexcept {
    if (view == kCanvasViewInvalid || view >= kCanvasViewMax) {
        return {};
    }
    const CanvasViewState& viewState = gAppState.canvasViews[view];
    if (viewState.id == kCanvasViewInvalid || viewState.canvas == kCanvasInvalid) {
        return {};
    }
    const CanvasState& canvas = gAppState.canvases[viewState.canvas];
    if (!canvas.rulerSnap || canvas.rulers.empty()) {
        return {};
    }
    if (lockedId != 0) {
        const Ruler* ruler = RulerFind(canvas.rulers, lockedId);
        if (!ruler || !ruler->enabled) {
            return {};
        }
        if (ruler->kind == RulerKind::Perspective) {
            if (gAppState.strokePerspectivePending) {
                return RulerSnap{
                    .x = gAppState.strokeKnotX,
                    .y = gAppState.strokeKnotY,
                    .distance = std::hypot(x - gAppState.strokeKnotX, y - gAppState.strokeKnotY),
                    .id = ruler->id,
                    .snapped = true,
                };
            }
            if (gAppState.strokePerspectiveAxis < kPerspectiveAxesMax) {
                return PerspectiveSnapAxis(*ruler, gAppState.strokePerspectiveAxis, gAppState.strokeKnotX,
                                           gAppState.strokeKnotY, x, y);
            }
            return {};
        }
        return RulerSnapOne(*ruler, x, y);
    }
    const double maxDist =
        kRulerSnapReachDips / std::max(static_cast<double>(std::abs(viewState.viewport.zoomX)), 1e-6);
    return RulerSnapBest(canvas.rulers, x, y, maxDist);
}

Ruler* AppActivePerspectiveRuler(CanvasState& canvas) noexcept {
    Ruler* fallback = nullptr;
    for (Ruler& ruler : canvas.rulers) {
        if (ruler.kind == RulerKind::Perspective && ruler.enabled) {
            if (ruler.selected) {
                return &ruler;
            }
            fallback = &ruler;
        }
    }
    return fallback;
}

const Ruler* AppActivePerspectiveRuler(const CanvasState& canvas) noexcept {
    const Ruler* fallback = nullptr;
    for (const Ruler& ruler : canvas.rulers) {
        if (ruler.kind == RulerKind::Perspective && ruler.enabled) {
            if (ruler.selected) {
                return &ruler;
            }
            fallback = &ruler;
        }
    }
    return fallback;
}

void AppRulerPerspectiveCreate(Window window) noexcept {
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return;
    }
    const CanvasViewState& viewState = gAppState.canvasViews[view];
    CanvasState& canvas = gAppState.canvases[viewState.canvas];
    const ToolState& tool = ToolCurrent(gAppState.tools);
    const double zoom = std::max(static_cast<double>(std::abs(viewState.viewport.zoomX)), 1e-6);
    const double viewSpan =
        std::max(static_cast<double>(std::min(viewState.rect.width, viewState.rect.height)) / zoom, 200.0);
    AppRulerHistoryPush(canvas, canvas.rulers);
    for (Ruler& existing : canvas.rulers) {
        if (existing.kind == RulerKind::Perspective) {
            existing.enabled = false;
            existing.selected = false;
        } else if (!RulerIsSymmetry(existing.kind)) {
            RulerSetSelected(existing, false);
        }
    }
    PerspectiveRuler rig{
        .centerX = static_cast<double>(viewState.viewport.posX),
        .centerY = static_cast<double>(viewState.viewport.posY),
        .refSize = viewSpan,
        .fovDegrees = static_cast<double>(tool.perspectiveFov),
        .horizonOffset = static_cast<double>(tool.perspectiveHorizon),
        .pitchDegrees = static_cast<double>(tool.perspectivePitch),
        .rollDegrees = static_cast<double>(tool.perspectiveRoll),
        .yawDegrees = static_cast<double>(tool.perspectiveYaw),
        .fisheye = static_cast<double>(tool.perspectiveFisheye),
        .gridDensity = static_cast<double>(tool.perspectiveGridDensity),
        .mode = tool.perspectiveMode,
        .selectedAxis = 0,
        .axes = {},
    };
    PerspectiveRigRebuild(rig);
    const bool wasModified = canvas.modified;
    canvas.rulers.push_back(Ruler{
        .line = {},
        .radial = {},
        .perspective = rig,
        .color = RulerDefaultColor(RulerKind::Perspective),
        .id = canvas.nextRulerId++,
        .kind = RulerKind::Perspective,
        .enabled = true,
        .selected = true,
    });
    canvas.modified = true;
    CanvasEdited(canvas.id, wasModified);
}

void AppRulerPerspectiveCycleAxis(Window window, int delta) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    if (Ruler* ruler = AppActivePerspectiveRuler(*canvas)) {
        PerspectiveCycleAxis(ruler->perspective, delta);
    }
}

void AppRulerHistoryPush(CanvasState& canvas, std::vector<Ruler> before) noexcept {
    canvas.rulerHistory.redo.clear();
    if (canvas.rulerHistory.undo.size() >= kRulerHistoryMax) {
        canvas.rulerHistory.undo.erase(canvas.rulerHistory.undo.begin());
    }
    canvas.rulerHistory.undo.push_back(std::move(before));
}

void AppRulerUndo(Window window) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->rulerHistory.undo.empty()) {
        return;
    }
    canvas->rulerHistory.redo.push_back(std::move(canvas->rulers));
    canvas->rulers = std::move(canvas->rulerHistory.undo.back());
    canvas->rulerHistory.undo.pop_back();
    if (gAppState.strokeRulerId != 0 && !RulerFind(canvas->rulers, gAppState.strokeRulerId)) {
        gAppState.strokeRulerId = 0;
        gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
        gAppState.strokePerspectivePending = false;
    }
    const bool wasModified = canvas->modified;
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppRulerRedo(Window window) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->rulerHistory.redo.empty()) {
        return;
    }
    canvas->rulerHistory.undo.push_back(std::move(canvas->rulers));
    canvas->rulers = std::move(canvas->rulerHistory.redo.back());
    canvas->rulerHistory.redo.pop_back();
    if (gAppState.strokeRulerId != 0 && !RulerFind(canvas->rulers, gAppState.strokeRulerId)) {
        gAppState.strokeRulerId = 0;
        gAppState.strokePerspectiveAxis = kPerspectiveAxisNone;
        gAppState.strokePerspectivePending = false;
    }
    const bool wasModified = canvas->modified;
    canvas->modified = true;
    CanvasEdited(canvas->id, wasModified);
}

void AppExportZoneNew(Window window, bool fromSelection) noexcept {
    ZoneScopedN("AppExportZoneNew");
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return;
    }
    const CanvasViewState& viewState = gAppState.canvasViews[view];
    CanvasState& canvas = gAppState.canvases[viewState.canvas];
    std::int64_t x = 0;
    std::int64_t y = 0;
    std::uint32_t width = kExportZoneWidthDefault;
    std::uint32_t height = kExportZoneHeightDefault;
    if (fromSelection && canvas.selection != kLayerInvalid && !SelectionEmpty(canvas.selectionBounds)) {
        const auto minX = static_cast<std::int64_t>(std::floor(canvas.selectionBounds.minX));
        const auto minY = static_cast<std::int64_t>(std::floor(canvas.selectionBounds.minY));
        const auto maxX = static_cast<std::int64_t>(std::ceil(canvas.selectionBounds.maxX));
        const auto maxY = static_cast<std::int64_t>(std::ceil(canvas.selectionBounds.maxY));
        x = minX;
        y = minY;
        width = static_cast<std::uint32_t>(
            std::clamp(maxX - minX, std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
        height = static_cast<std::uint32_t>(
            std::clamp(maxY - minY, std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
    } else {
        x = static_cast<std::int64_t>(std::llround(viewState.viewport.posX - (static_cast<double>(width) * 0.5)));
        y = static_cast<std::int64_t>(std::llround(viewState.viewport.posY - (static_cast<double>(height) * 0.5)));
    }
    for (ExportZone& existing : canvas.exportZones) {
        existing.selected = false;
    }
    const bool wasModified = canvas.modified;
    canvas.exportZones.push_back(ExportZone{
        .path = {},
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .id = canvas.nextExportZoneId++,
        .background = true,
        .selected = true,
    });
    canvas.modified = true;
    CanvasEdited(canvas.id, wasModified);
}

Text ActionBlocked(Window window, ActionId action, std::uint32_t arg) noexcept {
    const AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    const CanvasState* canvas = view == kCanvasViewInvalid ? nullptr : &app.canvases[app.canvasViews[view].canvas];
    const bool painting = app.stroke.canvas != kCanvasInvalid && !app.stroke.ended;
    const auto needsCanvas = [&] {
        return canvas ? Text::Count_ : Text::ReasonNoCanvas;
    };
    const auto needsEdit = [&] {
        if (!canvas) {
            return Text::ReasonNoCanvas;
        }
        return canvas->merge.result != kLayerInvalid ? Text::ReasonMerging : Text::Count_;
    };
    const auto needsLayer = [&] {
        const Text blocked = needsEdit();
        if (blocked != Text::Count_) {
            return blocked;
        }
        return canvas->activeLayer == kLayerInvalid ? Text::ReasonNoLayer : Text::Count_;
    };
    switch (action) {
        case ActionId::CanvasSave:
        case ActionId::CanvasSaveAs:
        case ActionId::LayerNew:
        case ActionId::LayerNewFolder:
            return needsEdit();
        case ActionId::CanvasExport: {
            const Text blocked = needsEdit();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (app.exporting.canvas != kCanvasInvalid || !app.exportQueue.empty()) {
                return Text::ReasonExporting;
            }
            TileGridPos min{};
            TileGridPos max{};
            const bool selected = canvas->selection != kLayerInvalid && !SelectionEmpty(canvas->selectionBounds);
            return selected || CanvasDrawnGrid(*canvas, min, max) ? Text::Count_ : Text::ReasonNothingDrawn;
        }
        case ActionId::ExportZoneNew:
            return needsCanvas();
        case ActionId::ExportZoneExport: {
            const Text blocked = needsEdit();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (app.exporting.canvas != kCanvasInvalid || !app.exportQueue.empty()) {
                return Text::ReasonExporting;
            }
            return ExportZoneFind(canvas->exportZones, arg) ? Text::Count_ : Text::ReasonNoExportZone;
        }
        case ActionId::ExportZoneExportSelected: {
            const Text blocked = needsEdit();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (app.exporting.canvas != kCanvasInvalid || !app.exportQueue.empty()) {
                return Text::ReasonExporting;
            }
            bool anySelected = false;
            for (const ExportZone& zone : canvas->exportZones) {
                if (!zone.selected) {
                    continue;
                }
                anySelected = true;
                if (zone.path.empty()) {
                    return Text::ReasonExportZoneNoPath;
                }
            }
            return anySelected ? Text::Count_ : Text::ReasonNoExportZoneSelected;
        }
        case ActionId::ExportZoneBrowse:
        case ActionId::ExportZoneDelete:
        case ActionId::ExportZoneFocus:
        case ActionId::ExportZoneDuplicate:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            return ExportZoneFind(canvas->exportZones, arg) ? Text::Count_ : Text::ReasonNoExportZone;
        case ActionId::RulerSnapToggle:
        case ActionId::RulerSymmetryToggle:
            return needsCanvas();
        case ActionId::RulerDelete:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            if (arg != 0) {
                return RulerFind(canvas->rulers, arg) ? Text::Count_ : Text::ReasonNoRuler;
            }
            return std::ranges::any_of(canvas->rulers, &Ruler::selected) ? Text::Count_ : Text::ReasonNoRulerSelected;
        case ActionId::RulerClear:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            return canvas->rulers.empty() ? Text::ReasonNoRuler : Text::Count_;
        case ActionId::RulerToggleEnabled:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            return RulerFind(canvas->rulers, arg) ? Text::Count_ : Text::ReasonNoRuler;
        case ActionId::RulerAxisPrevious:
        case ActionId::RulerAxisNext:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            return AppActivePerspectiveRuler(*canvas) ? Text::Count_ : Text::ReasonNoRuler;
        case ActionId::DebugBenchmark:
            if (app.benchmark.phase != BenchmarkPhase::None) {
                return Text::ReasonBenchmarking;
            }
            return app.exporting.canvas != kCanvasInvalid || !app.exportQueue.empty() ? Text::ReasonExporting
                                                                                      : Text::Count_;
        case ActionId::HistoryUndo:
        case ActionId::HistoryRedo: {
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            if (app.paste.canvas != kCanvasInvalid) {
                return Text::ReasonPainting;
            }
            if (AppTransforming() || AppColorAdjusting()) {
                return action == ActionId::HistoryUndo ? Text::Count_ : Text::ReasonPainting;
            }
            if (ToolCurrent(app.tools).target == ToolTarget::Ruler) {
                if (action == ActionId::HistoryUndo) {
                    return canvas->rulerHistory.undo.empty() ? Text::ReasonNoUndo : Text::Count_;
                }
                return canvas->rulerHistory.redo.empty() ? Text::ReasonNoRedo : Text::Count_;
            }
            const std::int32_t at = static_cast<std::int32_t>(canvas->history.current) + canvas->history.pending;
            if (action == ActionId::HistoryUndo) {
                return at > 0 ? Text::Count_ : Text::ReasonNoUndo;
            }
            return at < static_cast<std::int32_t>(canvas->history.records.size()) ? Text::Count_ : Text::ReasonNoRedo;
        }
        case ActionId::ToolSelect:
        case ActionId::ToolDuplicate:
            return ToolFind(app.tools, arg) ? Text::Count_ : Text::ReasonNoTool;
        case ActionId::ToolDelete: {
            if (!ToolFind(app.tools, arg)) {
                return Text::ReasonNoTool;
            }
            if (app.tools.library.size() <= 1) {
                return Text::ReasonLastTool;
            }
            for (const ToolbarSlot& slot : app.tools.slots) {
                if (std::ranges::contains(slot.tools, arg) && slot.tools.size() <= 1) {
                    return Text::ReasonLastTool;
                }
            }
            return Text::Count_;
        }
        case ActionId::ToolbarSlot:
            return std::ranges::contains(app.tools.slots, arg, &ToolbarSlot::id) ? Text::Count_ : Text::ReasonNoSlot;
        case ActionId::BrushRadius:
        case ActionId::BrushOpacity:
        case ActionId::BrushHardness:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            return painting ? Text::ReasonPainting : Text::Count_;
        case ActionId::BrushSmaller:
        case ActionId::BrushLarger:
        case ActionId::BrushOpacitySet:
            return painting ? Text::ReasonPainting : Text::Count_;
        case ActionId::LayerOpacity:
            if (painting) {
                return Text::ReasonPainting;
            }
            return needsLayer();
        case ActionId::LayerDelete:
        case ActionId::LayerMerge:
        case ActionId::LayerMoveUp:
        case ActionId::LayerMoveDown:
        case ActionId::LayerToggleHidden:
        case ActionId::LayerToggleLocked:
        case ActionId::LayerBlendNext:
        case ActionId::LayerBlendPrevious:
            return needsLayer();
        case ActionId::LayerSelectAbove:
        case ActionId::LayerSelectBelow:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            // The root folder is always last in the order.
            return canvas->layersOrder.size() > 2 ? Text::Count_ : Text::ReasonOneLayer;
        case ActionId::LayerActivate:
        case ActionId::ViewReset:
        case ActionId::ViewFlipHorizontal:
        case ActionId::ViewFlipVertical:
        case ActionId::ViewZoomIn:
        case ActionId::ViewZoomOut:
        case ActionId::ViewZoomActual:
            return needsCanvas();
        case ActionId::ViewBack:
        case ActionId::ViewForward: {
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            const CanvasViewState& state = app.canvasViews[view];
            if (action == ActionId::ViewBack) {
                return state.viewportUndo.empty() ? Text::ReasonNoViewBack : Text::Count_;
            }
            return state.viewportRedo.empty() ? Text::ReasonNoViewForward : Text::Count_;
        }
        case ActionId::ViewNavigate:
            return Text::ReasonHold;
        case ActionId::SelectionClear:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            if (canvas->selection == kLayerInvalid || SelectionEmpty(canvas->selectionBounds)) {
                return Text::ReasonNoSelection;
            }
            return painting ? Text::ReasonPainting : needsEdit();
        case ActionId::EditCopy:
        case ActionId::EditCut: {
            const Text blocked = needsLayer();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (canvas->selection == kLayerInvalid || SelectionEmpty(canvas->selectionBounds)) {
                return Text::ReasonNoSelection;
            }
            if (painting || app.paste.canvas != kCanvasInvalid) {
                return Text::ReasonPainting;
            }
            // Copying reads any layer that has pixels; cutting also erases them.
            const bool readable = !HasAnyFlag(canvas->layers[canvas->activeLayer].flags, LayerFlags::Folder);
            const bool paintable = LayerPaintable(*canvas, canvas->activeLayer);
            return (action == ActionId::EditCut ? paintable : readable) ? Text::Count_ : Text::ReasonNotPaintable;
        }
        case ActionId::EditPaste: {
            const Text blocked = needsEdit();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (painting || app.paste.canvas != kCanvasInvalid) {
                return Text::ReasonPainting;
            }
            return PlatformClipboardHasImage() ? Text::Count_ : Text::ReasonNoImage;
        }
        case ActionId::SelectionDelete: {
            const Text blocked = needsLayer();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (canvas->selection == kLayerInvalid || SelectionEmpty(canvas->selectionBounds)) {
                return Text::ReasonNoSelection;
            }
            if (app.stroke.canvas != kCanvasInvalid) {
                return Text::ReasonPainting;
            }
            return LayerPaintable(*canvas, canvas->activeLayer) ? Text::Count_ : Text::ReasonNotPaintable;
        }
        case ActionId::SelectionTransform: {
            const Text blocked = needsLayer();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (canvas->selection == kLayerInvalid || SelectionEmpty(canvas->selectionBounds)) {
                return Text::ReasonNoSelection;
            }
            if (app.stroke.canvas != kCanvasInvalid) {
                return Text::ReasonPainting;
            }
            const std::vector<Layer> targets = LayersSelectedPaintable(*canvas);
            if (targets.empty()) {
                return Text::ReasonNotPaintable;
            }
            const std::size_t perLayer = ((TransformTileCount(canvas->selectionBounds) + 16u) + 1u) & ~std::size_t{1u};
            return perLayer * targets.size() > kStrokeTransformTilesMax ? Text::ReasonSelectionTooLarge : Text::Count_;
        }
        case ActionId::SelectionColorAdjust:
        case ActionId::SelectionLevels: {
            const Text blocked = needsLayer();
            if (blocked != Text::Count_) {
                return blocked;
            }
            if (canvas->selection == kLayerInvalid || SelectionEmpty(canvas->selectionBounds)) {
                return Text::ReasonNoSelection;
            }
            if (app.stroke.canvas != kCanvasInvalid) {
                return Text::ReasonPainting;
            }
            return LayerPaintable(*canvas, canvas->activeLayer) ? Text::Count_ : Text::ReasonNotPaintable;
        }
        case ActionId::TransformApply:
        case ActionId::TransformCancel:
            return (AppTransforming() || AppColorAdjusting()) ? Text::Count_ : Text::ReasonNoTransform;
        case ActionId::CanvasOpenRecent:
            return arg < app.recentFiles.size() ? Text::Count_ : Text::ReasonNoRecent;
        case ActionId::CanvasRecentClear:
            return app.recentFiles.empty() ? Text::ReasonNoRecent : Text::Count_;
        case ActionId::BrushBuiltIn:
            return app.stroke.canvas != kCanvasInvalid ? Text::ReasonPainting : Text::Count_;
        case ActionId::BrushReload:
            return BrushShaderStroking(ToolCurrent(app.tools).shader) ? Text::ReasonPainting : Text::Count_;
        case ActionId::BrushTexture:
            if (arg >= ToolSource(app.tools, ToolCurrent(app.tools)).textures.size()) {
                return Text::ReasonNoTexture;
            }
            return app.stroke.canvas != kCanvasInvalid ? Text::ReasonPainting : Text::Count_;
        case ActionId::BrushExample:
            return arg < app.brushExamples.size() ? Text::Count_ : Text::ReasonNoExample;
        case ActionId::TagSelect:
        case ActionId::TagToggle:
        case ActionId::TagDelete:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            return arg < kTagMax && (canvas->tags & (std::uint64_t{1} << arg)) != 0 ? Text::Count_ : Text::ReasonNoTag;
        case ActionId::ViewDuplicate:
        case ActionId::ViewSplitRight:
        case ActionId::ViewSplitDown:
        case ActionId::ViewClose:
        case ActionId::ViewNextTab:
        case ActionId::ViewPreviousTab:
            return needsCanvas();
        case ActionId::TagNext:
        case ActionId::TagPrevious:
            if (!canvas) {
                return Text::ReasonNoCanvas;
            }
            if (canvas->tagsSelected == 0) {
                return Text::ReasonNoTagSelected;
            }
            return canvas->tagSelectedIslands.empty() ? Text::ReasonTagEmpty : Text::Count_;
        default:
            return Text::Count_;
    }
}

float AppZoomDefault(float dpiScale) noexcept {
    float zoom = gAppState.zoomDefault;
    if (gAppState.zoomDefaultTargetDpi) {
        const float ppi = gAppState.displayPpi > 0.0f
                              ? std::clamp(gAppState.displayPpi, kDisplayPpiMin, kDisplayPpiMax)
                              : std::clamp(96.0f * dpiScale, kDisplayPpiMin, kDisplayPpiMax);
        const float canvasDpi = std::clamp(gAppState.canvasDpi, kCanvasDpiMin, kCanvasDpiMax);
        zoom = ppi / (canvasDpi * std::max(0.1f, dpiScale));
    }
    return std::clamp(zoom, gAppState.zoomMin, gAppState.zoomMax);
}

float AppZoomSupported(Window window) noexcept {
    const auto state = WindowGetState(window);
    if (!state) {
        return kViewportZoomMin;
    }
    const CanvasView view = WindowCanvasView(window);
    const CanvasViewRect rect = view == kCanvasViewInvalid
                                  ? CanvasViewRect{.x = 0, .y = 0, .width = state->width, .height = state->height}
                                  : gAppState.canvasViews[view].rect;
    return TileZoomMin(static_cast<float>(rect.width) / state->dpiScale,
                       static_cast<float>(rect.height) / state->dpiScale, gAppState.tileLodBias);
}

Result<void> AppToggleFullscreen(Window window) noexcept {
    ZoneScopedN("AppToggleFullscreen");
    const auto state = WindowGetState(window);
    if (!state) {
        return std::unexpected(state.error());
    }
    const bool fullscreen = state->displayMode == WindowDisplayMode::Fullscreened;
    return WindowSetDisplayMode(window, fullscreen ? WindowDisplayMode::Normal : WindowDisplayMode::Fullscreened);
}

Result<void> AppTransformMode(Window window) noexcept {
    ZoneScopedN("AppTransformMode");
    if (ActionBlocked(window, ActionId::SelectionTransform, 0) != Text::Count_) {
        return {};
    }
    CanvasState& canvas = *WindowCanvas(window);
    if (canvas.history.pending != 0) {
        return {};
    }
    std::vector<Layer> targets = LayersSelectedPaintable(canvas);
    if (targets.empty()) {
        return {};
    }
    const SelectionBounds& source = canvas.selectionBounds;
    gAppState.transform = TransformState{.wasModified = canvas.modified};
    const Layer primaryLayer = targets.front();
    StrokeBegin(StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = {.x = (source.minX + source.maxX) * 0.5, .y = (source.minY + source.maxY) * 0.5, .pressure = 1.0f},
        .layer = primaryLayer,
        .layers = std::move(targets),
        .view = WindowCanvasView(window),
        .mode = StrokeMode::Paint,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::Transform,
    });
    CanvasEdited(canvas.id, gAppState.transform.wasModified);
    return {};
}

// Applying what moves nothing, or canceling, puts every tile back from its backup and records nothing.
void AppTransformEnd(bool apply) noexcept {
    ZoneScopedN("AppTransformEnd");
    if (!AppTransforming()) {
        return;
    }
    StrokeState& stroke = gAppState.stroke;
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    gAppState.transform.drag = TransformDrag::None;
    gAppState.transform.warpActive = false;
    gAppState.transform.warpPoint = -1;
    const bool unchanged = stroke.warp.active
                             ? (stroke.warp == StrokeBezierWarpFromTransform(StrokeTransform{}, stroke.selectionBefore))
                             : (stroke.transform == StrokeTransform{});
    if (!apply || unchanged) {
        StrokeTransformTo(StrokeTransform{});
        canvas.selectionBounds = stroke.selectionBefore;
        stroke.discard = true;
        if (!gAppState.transform.wasModified && canvas.modified) {
            canvas.modified = false;
            CanvasTitlesUpdate(canvas.id);
        }
    }
    StrokeEnd();
}

CanvasView AppWindowView(Window window) noexcept {
    if (window >= kWindowMax) {
        return kCanvasViewInvalid;
    }
    const WindowLayout& layout = gAppState.layouts[window];
    return layout.nodes[layout.focused].active;
}

std::uint32_t AppPaneTabs(Window window, std::uint8_t pane, std::span<CanvasView, kCanvasViewMax> tabs) noexcept {
    std::uint32_t count = 0;
    for (const CanvasViewState& view : gAppState.canvasViews) {
        if (view.id != kCanvasViewInvalid && view.window == window && view.pane == pane) {
            tabs[count++] = view.id;
        }
    }
    std::ranges::sort(tabs.first(count), {}, [](CanvasView view) { return gAppState.canvasViews[view].tab; });
    return count;
}

std::string AppCanvasTitle(Canvas canvas) noexcept {
    const CanvasState& state = gAppState.canvases[canvas];
    return state.modified ? CanvasName(state) + "*" : CanvasName(state);
}

void AppLayoutUpdate(Window window) noexcept {
    ZoneScopedN("AppLayoutUpdate");
    const auto state = WindowGetState(window);
    if (!state) {
        return;
    }
    for (CanvasViewState& view : gAppState.canvasViews) {
        if (view.id != kCanvasViewInvalid && view.window == window) {
            view.rect = {};
        }
    }
    // One pane of one tab covers the whole client area as a lone view always did, under the docked panels too.
    const WindowLayout& layout = gAppState.layouts[window];
    std::array<CanvasView, kCanvasViewMax> tabs{};
    const bool divided = layout.count > 1 || AppPaneTabs(window, 0, tabs) > 1;
    const CanvasViewRect& area = layout.area;
    LayoutLay(window, 0,
              divided && area.width > 0 && area.height > 0
                  ? area
                  : CanvasViewRect{.x = 0, .y = 0, .width = state->width, .height = state->height});
}

bool AppEyedropperActive() noexcept {
    const ToolState& tool = ToolCurrent(gAppState.tools);
    if (tool.target == ToolTarget::Color) {
        return true;
    }
    return tool.target == ToolTarget::Layer && tool.blendMode != BlendMode::Erase
        && KeymapHeld(gAppState.keymap, ActionId::ToolEyedropper, ActionContext::Canvas, gAppState.keyMods) >= 0;
}

bool AppTransforming() noexcept {
    const StrokeState& stroke = gAppState.stroke;
    return stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape == StrokeShape::Transform;
}

Result<void> AppColorAdjustMode(Window window, ColorAdjustMode mode) noexcept {
    ZoneScopedN("AppColorAdjustMode");
    const ActionId action =
        mode == ColorAdjustMode::Levels ? ActionId::SelectionLevels : ActionId::SelectionColorAdjust;
    if (ActionBlocked(window, action, 0) != Text::Count_) {
        return {};
    }
    CanvasState& canvas = *WindowCanvas(window);
    if (canvas.history.pending != 0) {
        return {};
    }
    const SelectionBounds& source = canvas.selectionBounds;
    gAppState.colorAdjust = ColorAdjustState{.mode = mode, .wasModified = canvas.modified};

    // Build per-channel histograms of the selected pixels when opening Levels.
    if (mode == ColorAdjustMode::Levels) {
        const auto tileOf = [](double pos) {
            return static_cast<TileAxis>(std::floor(pos / kTileSize));
        };
        std::vector<TileKey> layerKeys;
        std::vector<TileKey> maskKeys;
        for (const TileState& tile : canvas.tiles) {
            const TileGridPos gridPos = TileKeyGridPos(tile.key);
            if (TileKeyLayer(tile.key) == canvas.activeLayer && TileKeyMip(tile.key) == 0
                && gridPos.x >= tileOf(source.minX) && gridPos.x <= tileOf(source.maxX)
                && gridPos.y >= tileOf(source.minY) && gridPos.y <= tileOf(source.maxY)) {
                layerKeys.push_back(tile.key);
                maskKeys.push_back(TileKeyMake(canvas.selection, 0, gridPos));
            }
        }
        if (!layerKeys.empty()) {
            const std::size_t tileBytes = TileBytes(canvas.pixelFormat);
            std::vector<std::byte> layerPixels(layerKeys.size() * tileBytes);
            std::vector<std::byte> maskPixels(maskKeys.size() * tileBytes);
            if (CanvasTilesGet(canvas, layerKeys, layerPixels) && CanvasTilesGet(canvas, maskKeys, maskPixels)) {
                const std::size_t stride = layerKeys.size() > 64 ? 4 : layerKeys.size() > 16 ? 2 : 1;
                const std::size_t texelCount = layerKeys.size() * kTileSize * kTileSize;
                for (std::size_t i = 0; i < texelCount; i += stride) {
                    const std::size_t off = i * 4;
                    const auto maskA = std::to_integer<std::uint8_t>(maskPixels[off + 3]);
                    if (maskA == 0) {
                        continue;
                    }
                    const auto a = std::to_integer<std::uint8_t>(layerPixels[off + 3]);
                    ++gAppState.colorAdjust.histA[a];
                    if (a == 0) {
                        continue;
                    }
                    const auto unpremul = [a](std::byte raw) noexcept -> std::uint8_t {
                        const auto v = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(raw));
                        return static_cast<std::uint8_t>(std::min<std::uint32_t>((v * 255u + (a / 2u)) / a, 255u));
                    };
                    const std::uint8_t r = unpremul(layerPixels[off + 0]);
                    const std::uint8_t g = unpremul(layerPixels[off + 1]);
                    const std::uint8_t b = unpremul(layerPixels[off + 2]);
                    const auto luma = static_cast<std::uint8_t>((77u * r + 150u * g + 29u * b) >> 8);
                    ++gAppState.colorAdjust.histR[r];
                    ++gAppState.colorAdjust.histG[g];
                    ++gAppState.colorAdjust.histB[b];
                    ++gAppState.colorAdjust.histLuma[luma];
                }
            }
        }
    }

    StrokeBegin(StrokeBeginInfo{
        .brush = {},
        .color = Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        .point = {.x = (source.minX + source.maxX) * 0.5, .y = (source.minY + source.maxY) * 0.5, .pressure = 1.0f},
        .layer = canvas.activeLayer,
        .view = WindowCanvasView(window),
        .mode = StrokeMode::Paint,
        .blendMode = BlendMode::Normal,
        .shape = StrokeShape::ColorAdjust,
    });
    StrokeColorAdjustTo(ColorAdjustParams{.mode = mode});
    CanvasEdited(canvas.id, gAppState.colorAdjust.wasModified);
    return {};
}

void AppColorAdjustEnd(bool apply) noexcept {
    ZoneScopedN("AppColorAdjustEnd");
    if (!AppColorAdjusting()) {
        return;
    }
    StrokeState& stroke = gAppState.stroke;
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    const ColorAdjustParams identity{.mode = gAppState.colorAdjust.mode};
    const bool noOp = !apply
                   || (gAppState.colorAdjust.mode == ColorAdjustMode::ColorTweak
                           ? (stroke.colorAdjust.hue == 0.0f && stroke.colorAdjust.saturation == 0.0f
                              && stroke.colorAdjust.lightness == 0.0f && stroke.colorAdjust.contrast == 0.0f)
                           : (stroke.colorAdjust.curve == Curve{} || stroke.colorAdjust.channels == 0));
    if (noOp) {
        StrokeColorAdjustTo(identity);
        stroke.discard = true;
        if (!gAppState.colorAdjust.wasModified && canvas.modified) {
            canvas.modified = false;
            CanvasTitlesUpdate(canvas.id);
        }
    }
    StrokeEnd();
}

bool AppColorAdjusting() noexcept {
    const StrokeState& stroke = gAppState.stroke;
    return stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape == StrokeShape::ColorAdjust;
}

std::optional<TransformBox> AppTransformBox(Window window) noexcept {
    const AppState& app = gAppState;
    const CanvasView view = WindowCanvasView(window);
    if (view == kCanvasViewInvalid) {
        return std::nullopt;
    }
    if (AppTransforming()) {
        if (app.stroke.view != view) {
            return std::nullopt;
        }
        const bool hasPersp = AppActivePerspectiveRuler(app.canvases[app.stroke.canvas]) != nullptr;
        if (app.transform.warpActive && app.stroke.warp.active) {
            return TransformBox{
                .transform = app.stroke.transform,
                .source = app.stroke.selectionBefore,
                .warp = app.stroke.warp,
                .view = view,
                .plane = app.transform.plane,
                .hasPerspective = hasPersp,
            };
        }
        if (app.transform.planeFrame.valid) {
            StrokeTransform boxQuad{};
            if (TransformPlaneQuad(app.transform.params, app.transform.planeBounds, app.transform.planeFrame,
                                   boxQuad)) {
                StrokeBezierWarp cageWarp{};
                if (app.transform.planeFrame.fisheye > 1e-4
                    && !TransformPlaneCageWarp(app.transform.params, app.transform.planeBounds,
                                               app.transform.planeFrame, cageWarp)) {
                    cageWarp = {};
                }
                return TransformBox{
                    .transform = boxQuad,
                    .source = app.transform.planeBounds,
                    .warp = {},
                    .cageWarp = cageWarp,
                    .view = view,
                    .plane = app.transform.plane,
                    .hasPerspective = hasPersp,
                };
            }
        }
        return TransformBox{
            .transform = app.stroke.transform,
            .source = app.stroke.selectionBefore,
            .warp = {},
            .view = view,
            .plane = app.transform.plane,
            .hasPerspective = hasPersp,
        };
    }
    if (!HasAnyFlag(app.keyMods, KeyMod::Ctrl) || app.spaceDown || app.navigate.mode != NavigateMode::None
        || ActionBlocked(window, ActionId::SelectionTransform, 0) != Text::Count_) {
        return std::nullopt;
    }
    return TransformBox{
        .transform = {},
        .source = app.canvases[app.canvasViews[view].canvas].selectionBounds,
        .view = view,
    };
}

void AppLayerNew(Window window, bool folder) noexcept {
    ZoneScopedN("AppLayerNew");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    // Numbered after the layers, or folders, already there.
    int number = 1;
    for (const Layer id : canvas->layersOrder) {
        const LayerFlags flags = canvas->layers[id].flags;
        number += !HasAnyFlag(flags, LayerFlags::Internal) && HasAnyFlag(flags, LayerFlags::Folder) == folder ? 1 : 0;
    }
    std::array<char, kLayerNameLenMax> name{};
    std::format_to_n(name.data(), name.size() - 1, "{} {}", folder ? "Folder" : "Layer", number);
    const Layer root = static_cast<Layer>(canvas->layersOrder.size() - 1);
    const LayerCreateInfo createInfo{
        .height = canvas->activeLayer == kLayerInvalid
                    ? root
                    : static_cast<Layer>(canvas->layerHeights[canvas->activeLayer] + 1),
        .name = name,
        .flags = folder ? LayerFlags::Folder : LayerFlags::None,
    };
    const bool wasModified = canvas->modified;
    if (const auto layer = LayerNew(canvas->id, createInfo)) {
        canvas->activeLayer = *layer;
        canvas->selectedLayers.assign(1, *layer);
    }
    CanvasEdited(canvas->id, wasModified);
}

void AppLayerDelete(Window window) noexcept {
    ZoneScopedN("AppLayerDelete");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const bool wasModified = canvas->modified;
    if (const auto res = LayerDelete(canvas->id, LayersSelected(*canvas)); !res) {
        MIDORI_LOG_TRACE("AppLayerDelete: {}", ErrorMessage(res.error()));
    }
    CanvasEdited(canvas->id, wasModified);
}

void AppLayerMerge(Window window) noexcept {
    ZoneScopedN("AppLayerMerge");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->activeLayer == kLayerInvalid) {
        return;
    }
    const bool wasModified = canvas->modified;
    if (const auto res = LayerMerge(canvas->id, canvas->activeLayer); !res) {
        MIDORI_LOG_TRACE("AppLayerMerge: {}", ErrorMessage(res.error()));
    }
    CanvasEdited(canvas->id, wasModified);
}

void AppLayerMove(Window window, bool up) noexcept {
    ZoneScopedN("AppLayerMove");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->activeLayer == kLayerInvalid) {
        return;
    }
    const Layer layer = canvas->activeLayer;
    // In the order without the layer and what it holds, `bottom` is what was right above it.
    const auto bottom = static_cast<Layer>(canvas->layerHeights[layer] - canvas->layers[layer].descendants);
    if (!up && bottom == 0) {
        return;
    }
    const bool wasModified = canvas->modified;
    if (const auto res = LayerMove(canvas->id, layer, static_cast<Layer>(up ? bottom + 1 : bottom - 1)); !res) {
        MIDORI_LOG_TRACE("AppLayerMove: {}", ErrorMessage(res.error()));
    }
    CanvasEdited(canvas->id, wasModified);
}

void AppLayerSelect(Window window, bool up) noexcept {
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->layersOrder.size() < 2) {
        return;
    }
    const auto root = static_cast<Layer>(canvas->layersOrder.size() - 1);
    if (canvas->activeLayer == kLayerInvalid) {
        canvas->activeLayer = canvas->layersOrder[root - 1];
        canvas->selectedLayers.assign(1, canvas->activeLayer);
        return;
    }
    const Layer height = canvas->layerHeights[canvas->activeLayer];
    if (up && height + 1 < root) {
        canvas->activeLayer = canvas->layersOrder[height + 1];
    } else if (!up && height > 0) {
        canvas->activeLayer = canvas->layersOrder[height - 1];
    }
    canvas->selectedLayers.assign(1, canvas->activeLayer);
}

void AppLayerToggleHidden(Window window) noexcept {
    ZoneScopedN("AppLayerToggleHidden");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const std::vector<Layer> layers = LayersSelected(*canvas);
    if (layers.empty()) {
        return;
    }
    // All the same way, the opposite of the top one.
    const bool hidden = !LayerPropertiesGet(*canvas, layers.front()).hidden;
    std::vector<LayerProperties> after;
    for (const Layer layer : layers) {
        after.push_back(LayerPropertiesGet(*canvas, layer));
        after.back().hidden = hidden;
    }
    LayersPropertiesEdit(*canvas, layers, after);
}

void AppLayerToggleLocked(Window window) noexcept {
    ZoneScopedN("AppLayerToggleLocked");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const std::vector<Layer> layers = LayersSelected(*canvas);
    if (layers.empty()) {
        return;
    }
    // All the same way, the opposite of the top one.
    const bool locked = !LayerPropertiesGet(*canvas, layers.front()).locked;
    std::vector<LayerProperties> after;
    for (const Layer layer : layers) {
        after.push_back(LayerPropertiesGet(*canvas, layer));
        after.back().locked = locked;
    }
    LayersPropertiesEdit(*canvas, layers, after);
}

void AppLayerBlendMode(Window window, BlendMode blendMode) noexcept {
    ZoneScopedN("AppLayerBlendMode");
    CanvasState* canvas = WindowCanvas(window);
    if (!canvas) {
        return;
    }
    const std::vector<Layer> layers = LayersSelected(*canvas);
    std::vector<LayerProperties> after;
    for (const Layer layer : layers) {
        after.push_back(LayerPropertiesGet(*canvas, layer));
        after.back().blendMode = blendMode;
    }
    LayersPropertiesEdit(*canvas, layers, after);
}

void AppLayerBlendModeCycle(Window window, bool next) noexcept {
    const CanvasState* canvas = WindowCanvas(window);
    if (!canvas || canvas->activeLayer == kLayerInvalid) {
        return;
    }
    constexpr int kCount = std::to_underlying(BlendMode::Count_);
    const int current = std::to_underlying(canvas->layers[canvas->activeLayer].blendMode);
    AppLayerBlendMode(window, static_cast<BlendMode>((current + (next ? 1 : kCount - 1)) % kCount));
}

Result<void> AppQuit() noexcept {
    ZoneScopedN("AppQuit");
    gAppState.openFiles.clear();
    for (Window window = 0; window < kWindowMax; ++window) {
        if (!WindowGetState(window)) {
            continue;
        }
        if (const auto res = AppWindowClose(window); !res) {
            return res;
        }
        if (WindowGetState(window)) {
            break;
        }
    }
    return {};
}

Result<void> AppWindowClose(Window window) noexcept {
    ZoneScopedN("AppWindowClose");
    // Each canvas no other window shows, its tab brought up while asked.
    for (const CanvasViewState& view : gAppState.canvasViews) {
        if (view.id == kCanvasViewInvalid || view.window != window || !gAppState.canvases[view.canvas].modified
            || CanvasShownOutside(view.canvas, window)
            || std::ranges::any_of(gAppState.canvasViews.begin(), gAppState.canvasViews.begin() + view.id,
                                   [&view](const CanvasViewState& before) {
                                       return before.id != kCanvasViewInvalid && before.window == view.window
                                           && before.canvas == view.canvas;
                                   })) {
            continue;
        }
        ViewActivate(view.id);
        switch (AppAskSave(window, CanvasName(gAppState.canvases[view.canvas]))) {
            case DialogChoice::Yes:
                if (const auto saved = CanvasSaveWithDialogs(window, view.canvas, false); !saved || !*saved) {
                    return {};
                }
                break;
            case DialogChoice::No:
                break;
            case DialogChoice::Cancel:
                return {};
        }
    }
    // Closing the last window ends the app, with no window left to ask at exit.
    WindowPlacementKeep(window);
    std::vector<OpenFile>& openFiles = gAppState.openFiles;
    const auto group = static_cast<std::uint8_t>(openFiles.empty() ? 0 : openFiles.back().window + 1);
    for (std::uint8_t pane = 0; pane < gAppState.layouts[window].count; ++pane) {
        std::array<CanvasView, kCanvasViewMax> tabs{};
        const std::uint32_t count = AppPaneTabs(window, pane, tabs);
        for (std::uint32_t i = 0; i < count; ++i) {
            const CanvasViewState& view = gAppState.canvasViews[tabs[i]];
            const CanvasState& canvas = gAppState.canvases[view.canvas];
            if (!canvas.path.empty() && !std::ranges::contains(openFiles, canvas.path, &OpenFile::path)
                && openFiles.size() < kCanvasViewMax && group < kWindowMax) {
                openFiles.push_back(OpenFile{.path = canvas.path,
                                             .viewport = view.viewport,
                                             .tagsChecked = canvas.tagsChecked,
                                             .window = group});
            }
        }
    }
    return WindowDestroy(window);
}

} // namespace Midori
