#include "midori/stroke.hpp"

#include "midori/app.hpp"
#include "midori/graphics.hpp"
#include "midori/history.hpp"
#include "midori/layer.hpp"
#include "midori/log.hpp"
#include "midori/tile.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <span>
#include <vector>

#include <tracy/Tracy.hpp>

namespace Midori {

namespace {

float BrushInputValue(BrushInput input, const MdslDab& inputs) noexcept {
    switch (input) {
        case BrushInput::Pressure:
            return inputs.pressure;
        case BrushInput::TiltX:
            return (inputs.tiltX + 1.0f) * 0.5f;
        case BrushInput::TiltY:
            return (inputs.tiltY + 1.0f) * 0.5f;
        case BrushInput::Speed:
            return std::hypot(inputs.velocityX, inputs.velocityY) / kStrokeSpeedFull;
        case BrushInput::Random:
            return inputs.random;
        case BrushInput::Count_:
            break;
    }
    return 1.0f;
}

// How many updates an ended stroke waits for its tiles to stream in before what they missed is dropped.
constexpr std::uint32_t kStrokeWaitUpdates = 300;
// DIPs of low-pass filter distance per unit of smoothing above 1, and DIPs between Catmull-Rom knots per unit.
constexpr double kStrokeSmoothingFilterDips = 3.0;
constexpr double kStrokeSmoothingKnotDips = 1.5;
constexpr double kStrokeSplineStepDips = 1.5;
constexpr int kStrokeSplineStepsMax = 64;

[[nodiscard]] std::uint16_t TileTexel(float pos, TileAxis origin) noexcept {
    return static_cast<std::uint16_t>(std::clamp(static_cast<TileAxis>(pos) - origin, 0, kTileSize));
}

// The Morton bits of the 32^2 blocks the texel rect [minX, maxX) x [minY, maxY) overlaps.
[[nodiscard]] std::uint64_t TileBlocksMask(std::uint32_t minX, std::uint32_t minY, std::uint32_t maxX,
                                           std::uint32_t maxY) noexcept {
    if (minX >= maxX || minY >= maxY) {
        return 0;
    }
    if (minX == 0 && minY == 0 && maxX == kTileSize && maxY == kTileSize) {
        return ~std::uint64_t{0};
    }
    std::uint64_t mask = 0;
    for (std::uint32_t y = minY / kTileAtlasBlockSize; y <= (maxY - 1) / kTileAtlasBlockSize; ++y) {
        for (std::uint32_t x = minX / kTileAtlasBlockSize; x <= (maxX - 1) / kTileAtlasBlockSize; ++x) {
            mask |= std::uint64_t{1} << TileBlockIndex(x, y);
        }
    }
    return mask;
}

// The level 1-3 tiles of a tile the stroke reaches for the first time. The loaded ones follow its paint, see
// RecordStroke: edited from now on, so a download requested before does not count. The others would come back stale
// and are deleted, built again once the stroke is released. Deleting moves tiles around.
void StrokeMipsPrepare(Canvas canvasId, TileKey key) noexcept {
    ZoneScopedN("StrokeMipsPrepare");
    CanvasState& canvas = gAppState.canvases[canvasId];
    for (TileMip mip = 1; mip < kTileMipMax; ++mip) {
        const auto found = canvas.tileIndices.find(TileKeyWithMip(key, mip));
        if (found == canvas.tileIndices.end()) {
            continue;
        }
        TileState& tile = canvas.tiles[found->second];
        if (tile.cell != kTileAtlasCellInvalid) {
            tile.flags = (tile.flags | TileFlags::Modified) & ~TileFlags::CachedDisk;
            TileAtlasCellSyncPinned(tile);
            ++tile.edits;
            continue;
        }
        const Tile stale{
            .canvas = canvasId,
            .mip = mip,
            .layer = static_cast<Layer>(key >> kTileLayerBitOffset),
            .gridPos = TileKeyGridPos(key),
        };
        if (!TileDelete(stale)) {
            MIDORI_LOG_WARN("stroke: stale tile {:#018x} level {} not deleted", key, mip);
        }
    }
}

// Paint from here on goes into the tile: it gets its cell and a backup of what it holds now. A tile the stroke created
// is still clear, so the clear cell serves as its backup.
void StrokeTileAttach(CanvasState& canvas, StrokeTile& tile, TileState& tileState, bool created) noexcept {
    ZoneScopedN("StrokeTileAttach");
    const bool isSelection = TileAtlasCellIsSelection(tileState.cell);
    if (created) {
        tile.cell = tileState.cell;
        tile.backupCell = isSelection ? kSelectionCellClear : kTileAtlasCellClear;
        tile.backedUp = true;
        ++tileState.edits;
        return;
    }
    if (TileAtlasCellIsConstant(tileState.cell)) {
        // Copy-on-write: promote immutable constant selection cell (solid/clear) to a mutable R8 slice.
        const TileAtlasCell mutableCell = SelectionAtlasCellTake(canvas.id, tile.key, true);
        if (mutableCell == kTileAtlasCellInvalid) {
            if (GraphicsSelectionAtlasPending()) {
                return;
            }
            tile.cell = tileState.cell;
            MIDORI_LOG_WARN("stroke: no selection cell to promote tile {:#018x}, it stays unpainted", tile.key);
            return;
        }
        tile.backupCell = tileState.cell;
        tile.backedUp = true;
        tileState.cell = mutableCell;
        tile.cell = mutableCell;
        // Fresh mutableCell is uninitialized VRAM: dirty the entire tile so GpuStroke overwrites every texel.
        tile.dirtyMinX = 0;
        tile.dirtyMinY = 0;
        tile.dirtyMaxX = kTileSize;
        tile.dirtyMaxY = kTileSize;
        tileState.flags = (tileState.flags | TileFlags::Loaded | TileFlags::Editable | TileFlags::Modified)
                        & ~TileFlags::CachedDisk;
        TileAtlasCellSyncPinned(tileState);
        ++tileState.edits;
        return;
    }
    const TileAtlasCell backupCell = isSelection ? SelectionAtlasCellTake(kCanvasInvalid, tile.key, true)
                                                 : TileAtlasCellTake(TileKeyMip(tile.key), kCanvasInvalid, tile.key, true);
    if (backupCell == kTileAtlasCellInvalid) {
        // If a new atlas is being allocated asynchronously, leave tile.cell invalid so StrokeUpdate retries once ready.
        if (isSelection ? GraphicsSelectionAtlasPending() : GraphicsTileAtlasPending()) {
            return;
        }
        tile.cell = tileState.cell;
        MIDORI_LOG_WARN("stroke: no atlas cell to back up tile {:#018x}, it stays unpainted", tile.key);
        return;
    }
    tile.cell = tileState.cell;
    tile.backupCell = backupCell;
    tileState.flags = (tileState.flags | TileFlags::Modified) & ~TileFlags::CachedDisk;
    TileAtlasCellSyncPinned(tileState);
    ++tileState.edits;
    if (TileKeyLayer(tile.key) != canvas.selection) {
        LayerCompositesTouch(canvas, tile.key);
    }
}

// Registers `index` (in `stroke.tiles`) in its 8x8 Morton chunk, appending a new chunk when needed.
void StrokeTileChunkInsert(StrokeState& stroke, TileKey key, std::uint32_t index) noexcept {
    const TileGridPos gridPos = TileKeyGridPos(key);
    const std::uint64_t chunkKey = StrokeChunkKey(TileKeyLayer(key), gridPos);
    const std::uint8_t slot =
        TileBlockIndex(static_cast<std::uint32_t>(gridPos.x & 7), static_cast<std::uint32_t>(gridPos.y & 7));
    for (std::size_t i = 0; i < stroke.tileChunkKeys.size(); ++i) {
        if (stroke.tileChunkKeys[i] == chunkKey) {
            stroke.tileChunks[i].present |= std::uint64_t{1} << slot;
            stroke.tileChunks[i].indices[slot] = index;
            return;
        }
    }
    stroke.tileChunkKeys.push_back(chunkKey);
    StrokeTileChunk chunk{};
    chunk.present = std::uint64_t{1} << slot;
    chunk.indices[slot] = index;
    stroke.tileChunks.push_back(chunk);
}

// The tile of `layer` at `gridPos` takes in the texels [minX, maxX) x [minY, maxY): they are recomputed from the dabs
// since `firstDab` from its backup. A missing tile is created when `create`.
void TileTouch(StrokeState& stroke, Layer layer, TileGridPos gridPos, std::uint16_t minX, std::uint16_t minY,
               std::uint16_t maxX, std::uint16_t maxY, std::uint32_t firstDab, bool create) noexcept {
    if (minX >= maxX || minY >= maxY) {
        return;
    }
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    const TileKey key = TileKeyMake(layer, 0, gridPos);
    // Fast path: tile is already in this stroke and its pending dirty rect already covers [min, max).
    std::uint32_t strokeIndex = StrokeTileFindIndex(stroke, key);
    if (strokeIndex != kStrokeTileInvalid) {
        StrokeTile& existing = stroke.tiles[strokeIndex];
        if (!TileAtlasCellIsConstant(existing.cell) && existing.dirtyMinX <= minX && existing.dirtyMinY <= minY
            && existing.dirtyMaxX >= maxX && existing.dirtyMaxY >= maxY) {
            TileAtlasCellMarkVisible(existing.cell);
            return;
        }
        if (existing.cell != kTileAtlasCellInvalid && existing.backupCell == kTileAtlasCellInvalid) {
            return;
        }
    }
    auto found = canvas.tileIndices.find(key);
    const bool created = found == canvas.tileIndices.end();
    if (created) {
        const Tile tile{.canvas = stroke.canvas, .mip = 0, .layer = layer, .gridPos = gridPos};
        if (!create || !TileNew(tile)) {
            return;
        }
        found = canvas.tileIndices.find(key);
    }
    if (strokeIndex == kStrokeTileInvalid) {
        StrokeMipsPrepare(stroke.canvas, key);
        found = canvas.tileIndices.find(key);
        strokeIndex = static_cast<std::uint32_t>(stroke.tiles.size());
        stroke.tiles.push_back(StrokeTile{
            .key = key,
            .touched = 0,
            .firstDab = firstDab,
            .cell = kTileAtlasCellInvalid,
            .backupCell = kTileAtlasCellInvalid,
            .dirtyMinX = kTileSize,
            .dirtyMinY = kTileSize,
            .dirtyMaxX = 0,
            .dirtyMaxY = 0,
            .backedUp = false,
        });
        StrokeTileChunkInsert(stroke, key, strokeIndex);
        // A tile not streamed in yet waits, see StrokeUpdate: the GPU recomputes every dab since firstDab
        // from its backup, so it joins late without losing any.
        TileState& tileState = canvas.tiles[found->second];
        if (tileState.cell != kTileAtlasCellInvalid && (created || HasAnyFlag(tileState.flags, TileFlags::Loaded))) {
            // A dab can reach past the view; taking the backup cell must not evict the tile itself.
            tileState.visibleFrame = gAppState.frame;
            TileAtlasCellMarkVisible(tileState.cell);
            StrokeTileAttach(canvas, stroke.tiles[strokeIndex], tileState, created);
        }
    }
    StrokeTile& tile = stroke.tiles[strokeIndex];
    TileState& tileState = canvas.tiles[found->second];
    if (TileAtlasCellIsConstant(tile.cell)) {
        // Previously classified as constant solid/clear during this stroke; now an edge crossed it -> promote to R8.
        const TileAtlasCell mutableCell = SelectionAtlasCellTake(stroke.canvas, key, true);
        if (mutableCell == kTileAtlasCellInvalid) {
            return;
        }
        tileState.cell = mutableCell;
        tile.cell = mutableCell;
        tileState.flags = (tileState.flags | TileFlags::Loaded | TileFlags::Editable | TileFlags::Modified)
                        & ~TileFlags::CachedDisk;
        TileAtlasCellSyncPinned(tileState);
        minX = 0;
        minY = 0;
        maxX = kTileSize;
        maxY = kTileSize;
    }
    tileState.visibleFrame = gAppState.frame;
    TileAtlasCellMarkVisible(tileState.cell);
    if (tile.cell != kTileAtlasCellInvalid && tile.backupCell == kTileAtlasCellInvalid) {
        return;
    }
    tile.dirtyMinX = std::min(tile.dirtyMinX, minX);
    tile.dirtyMinY = std::min(tile.dirtyMinY, minY);
    tile.dirtyMaxX = std::max(tile.dirtyMaxX, maxX);
    tile.dirtyMaxY = std::max(tile.dirtyMaxY, maxY);
    if (tile.touched != ~std::uint64_t{0}) {
        tile.touched |= TileBlocksMask(minX, minY, maxX, maxY);
    }
    if (tile.cell != kTileAtlasCellInvalid) {
        ++tileState.edits;
        if (layer != canvas.selection) {
            LayerCompositesTouch(canvas, key);
        }
    }
    canvas.modified = true;
}

// Erasing or intersecting nothing leaves nothing.
[[nodiscard]] bool StrokeCreates(StrokeMode mode) noexcept {
    return mode != StrokeMode::Erase && mode != StrokeMode::Intersect;
}

// Every tile of `layer` the box [minX, maxX] x [minY, maxY] overlaps, in canvas units from the stroke's origin tile,
// takes in its texels there.
void BoxTouch(StrokeState& stroke, Layer layer, float minX, float minY, float maxX, float maxY, std::uint32_t firstDab,
              bool create) noexcept {
    const auto tileOf = [](float pos) {
        return static_cast<TileAxis>(std::floor(pos / static_cast<float>(kTileSize)));
    };
    for (TileAxis y = tileOf(minY); y <= tileOf(maxY); ++y) {
        for (TileAxis x = tileOf(minX); x <= tileOf(maxX); ++x) {
            const TileAxis originX = x * kTileSize;
            const TileAxis originY = y * kTileSize;
            TileTouch(stroke, layer, TileGridPos{.x = stroke.origin.x + x, .y = stroke.origin.y + y},
                      TileTexel(std::floor(minX), originX), TileTexel(std::floor(minY), originY),
                      TileTexel(std::ceil(maxX), originX), TileTexel(std::ceil(maxY), originY), firstDab, create);
        }
    }
}

// 0..1, the same for the same seed and stamp, so a stroke's stamps keep theirs. PCG's output hash.
float StampRandom(std::uint32_t seed, std::uint32_t stamp) noexcept {
    std::uint32_t h = ((seed + stamp) * 747796405U) + 2891336453U;
    h = ((h >> ((h >> 28U) + 4U)) ^ h) * 277803737U;
    h = (h >> 22U) ^ h;
    return static_cast<float>(h >> 8U) * 0x1p-24f;
}

// The inputs at `point`, the stroke's at its last point before: the velocity follows the pen over
// kStrokeVelocitySmoothing, and the direction keeps the last one while the pen does not move.
MdslDab InputsAt(const StrokeState& stroke, const StrokePoint& point) noexcept {
    const MdslDab& before = stroke.inputs;
    MdslDab inputs = before;
    inputs.pressure = point.pressure;
    inputs.tiltX = point.tiltX;
    inputs.tiltY = point.tiltY;
    inputs.time = static_cast<float>(std::max(point.time - stroke.first.time, 0.0));
    const double dx = point.x - stroke.last.x;
    const double dy = point.y - stroke.last.y;
    const double length = std::hypot(dx, dy);
    inputs.along = before.along + static_cast<float>(length);
    if (length > 0.0) {
        inputs.directionX = static_cast<float>(dx / length);
        inputs.directionY = static_cast<float>(dy / length);
    }
    // Clocks count in milliseconds, so points can share a time: they keep the velocity until one does not.
    if (const double dt = point.time - stroke.last.time; dt > 0.0) {
        const auto follow = static_cast<float>(1.0 - std::exp(-dt / kStrokeVelocitySmoothing));
        inputs.velocityX = std::lerp(before.velocityX, static_cast<float>(dx / dt), follow);
        inputs.velocityY = std::lerp(before.velocityY, static_cast<float>(dy / dt), follow);
    }
    return inputs;
}

// Its distance to the next stamp, which takes `inputs` and the stroke's next random value. The stamp is dropped once
// the stroke holds kStrokeDabMax. When active symmetry transforms exist, emits one mirrored/rotated copy per transform.
float DabAdd(StrokeState& stroke, double x, double y, MdslDab inputs) noexcept {
    ZoneScopedN("DabAdd");
    inputs.random = StampRandom(stroke.seed, stroke.stamps++);
    const StrokeStamp stamp = StrokeStampAt(gAppState.tools.shaders[stroke.shader].brush, stroke.brush, stroke.curves,
                                            inputs);
    if (stroke.dabs.size() >= kStrokeDabMax) {
        return stamp.spacing;
    }
    const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
    const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
    const double stampX = x + stamp.offsetX;
    const double stampY = y + stamp.offsetY;
    const auto pushDab = [&](double px, double py, const MdslDab& dabInputs) {
        if (stroke.dabs.size() >= kStrokeDabMax) {
            return;
        }
        const StrokeDab dab{
            .x = static_cast<float>(px - originX),
            .y = static_cast<float>(py - originY),
            .radius = stamp.radius,
            .width = 0.0f,
            .height = 0.0f,
            .inputs = dabInputs,
            .params = stamp.params,
        };
        const auto index = static_cast<std::uint32_t>(stroke.dabs.size());
        stroke.dabs.push_back(dab);
        const float reach = dab.radius + 1.0f;
        BoxTouch(stroke, stroke.layer, dab.x - reach, dab.y - reach, dab.x + reach, dab.y + reach, index,
                 StrokeCreates(stroke.mode));
    };
    pushDab(stampX, stampY, inputs);
    for (const RulerSymmetryTransform& sym : stroke.symmetries) {
        double sx = 0.0;
        double sy = 0.0;
        RulerSymmetryPoint(sym, stampX, stampY, sx, sy);
        MdslDab symInputs = inputs;
        RulerSymmetryVector(sym, inputs.directionX, inputs.directionY, symInputs.directionX, symInputs.directionY);
        RulerSymmetryVector(sym, inputs.velocityX, inputs.velocityY, symInputs.velocityX, symInputs.velocityY);
        RulerSymmetryVector(sym, inputs.tiltX, inputs.tiltY, symInputs.tiltX, symInputs.tiltY);
        pushDab(sx, sy, symInputs);
    }
    return stamp.spacing;
}

// Touches the bounding box of every contour stored in `dabs[firstVertex, ...)`, one texel around.
void ContoursTouch(StrokeState& stroke, std::size_t firstVertex) noexcept {
    if (stroke.dabs.size() < firstVertex + 3) {
        return;
    }
    std::size_t start = firstVertex;
    while (start < stroke.dabs.size()) {
        std::size_t end = start + 1;
        while (end < stroke.dabs.size() && stroke.dabs[end].radius <= 0.5f) {
            ++end;
        }
        if (end - start >= 3) {
            const auto contour = std::span(stroke.dabs).subspan(start, end - start);
            BoxTouch(stroke, stroke.layer, std::ranges::min(contour, {}, &StrokeDab::x).x - 1.0f,
                     std::ranges::min(contour, {}, &StrokeDab::y).y - 1.0f,
                     std::ranges::max(contour, {}, &StrokeDab::x).x + 1.0f,
                     std::ranges::max(contour, {}, &StrokeDab::y).y + 1.0f, 0, StrokeCreates(stroke.mode));
        }
        start = end;
    }
}

// Appends `verts` as a closed contour, plus one transformed contour per active symmetry, marking the first vertex of
// each contour with `radius = 1.0f` when symmetries are active.
void ContoursEmit(StrokeState& stroke, std::span<const std::pair<double, double>> verts) noexcept {
    if (verts.empty()) {
        return;
    }
    const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
    const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
    const bool multi = !stroke.symmetries.empty();
    const auto emitPoint = [&](double px, double py, bool contourStart) {
        if (stroke.dabs.size() >= kStrokeDabMax) {
            return;
        }
        stroke.dabs.push_back(StrokeDab{
            .x = static_cast<float>(px - originX),
            .y = static_cast<float>(py - originY),
            .radius = contourStart ? 1.0f : 0.0f,
            .width = 0.0f,
            .height = 0.0f,
            .inputs = {},
            .params = {},
        });
    };
    for (std::size_t i = 0; i < verts.size(); ++i) {
        emitPoint(verts[i].first, verts[i].second, multi && i == 0);
    }
    for (const RulerSymmetryTransform& sym : stroke.symmetries) {
        for (std::size_t i = 0; i < verts.size(); ++i) {
            double sx = 0.0;
            double sy = 0.0;
            RulerSymmetryPoint(sym, verts[i].first, verts[i].second, sx, sy);
            emitPoint(sx, sy, i == 0);
        }
    }
}

[[nodiscard]] bool SelectionTileSetConstant(StrokeState& stroke, TileGridPos gridPos,
                                            TileAtlasCell constantCell) noexcept;

// Touches [minX, maxX] x [minY, maxY] for a selection Rect stroke against `dab`, classifying strictly interior and
// strictly exterior tiles on CPU as constant solid/clear so only the 1-tile perimeter runs GpuStroke.
void SelectionRectBoxTouch(StrokeState& stroke, const StrokeDab& dab, float minX, float minY, float maxX, float maxY,
                           bool create) noexcept {
    ZoneScopedN("SelectionRectBoxTouch");
    const auto tileOf = [](float pos) {
        return static_cast<TileAxis>(std::floor(pos / static_cast<float>(kTileSize)));
    };
    const float rx0 = dab.x;
    const float ry0 = dab.y;
    const float rx1 = dab.x + dab.width;
    const float ry1 = dab.y + dab.height;
    const CanvasState& canvas = gAppState.canvases[stroke.canvas];
    const Layer layer = stroke.layer;
    for (TileAxis y = tileOf(minY); y <= tileOf(maxY); ++y) {
        for (TileAxis x = tileOf(minX); x <= tileOf(maxX); ++x) {
            const TileAxis originX = x * kTileSize;
            const TileAxis originY = y * kTileSize;
            const float tx0 = static_cast<float>(originX);
            const float ty0 = static_cast<float>(originY);
            const float tx1 = static_cast<float>(originX + kTileSize);
            const float ty1 = static_cast<float>(originY + kTileSize);
            const TileGridPos gridPos{.x = stroke.origin.x + x, .y = stroke.origin.y + y};
            const bool inside = tx0 >= rx0 + 1.0f && tx1 <= rx1 - 1.0f && ty0 >= ry0 + 1.0f && ty1 <= ry1 - 1.0f;
            const bool outside = tx1 <= rx0 - 1.0f || tx0 >= rx1 + 1.0f || ty1 <= ry0 - 1.0f || ty0 >= ry1 + 1.0f;
            if (inside || outside) {
                const TileKey key = TileKeyMake(layer, 0, gridPos);
                const std::uint32_t existingIdx = StrokeTileFindIndex(stroke, key);
                if (existingIdx == kStrokeTileInvalid) {
                    const auto found = canvas.tileIndices.find(key);
                    if (stroke.mode == StrokeMode::Paint && found != canvas.tileIndices.end()
                        && canvas.tiles[found->second].cell == kSelectionCellSolid) {
                        continue;
                    }
                    if ((stroke.mode == StrokeMode::Erase || stroke.mode == StrokeMode::Intersect)
                        && found == canvas.tileIndices.end()) {
                        continue;
                    }
                }
                if (stroke.mode == StrokeMode::Paint) {
                    if (inside && SelectionTileSetConstant(stroke, gridPos, kSelectionCellSolid)) {
                        continue;
                    }
                    if (outside) {
                        if (existingIdx == kStrokeTileInvalid) {
                            continue;
                        }
                        if (TileAtlasCellIsConstant(stroke.tiles[existingIdx].backupCell)
                            && SelectionTileSetConstant(stroke, gridPos, stroke.tiles[existingIdx].backupCell)) {
                            continue;
                        }
                    }
                } else if (stroke.mode == StrokeMode::Replace) {
                    if (SelectionTileSetConstant(stroke, gridPos, inside ? kSelectionCellSolid : kSelectionCellClear)) {
                        continue;
                    }
                } else if (stroke.mode == StrokeMode::Erase) {
                    if (inside && SelectionTileSetConstant(stroke, gridPos, kSelectionCellClear)) {
                        continue;
                    }
                    if (outside) {
                        if (existingIdx == kStrokeTileInvalid) {
                            continue;
                        }
                        if (TileAtlasCellIsConstant(stroke.tiles[existingIdx].backupCell)
                            && SelectionTileSetConstant(stroke, gridPos, stroke.tiles[existingIdx].backupCell)) {
                            continue;
                        }
                    }
                } else if (stroke.mode == StrokeMode::Intersect) {
                    if (outside && SelectionTileSetConstant(stroke, gridPos, kSelectionCellClear)) {
                        continue;
                    }
                    if (inside) {
                        if (existingIdx == kStrokeTileInvalid) {
                            continue;
                        }
                        if (TileAtlasCellIsConstant(stroke.tiles[existingIdx].backupCell)
                            && SelectionTileSetConstant(stroke, gridPos, stroke.tiles[existingIdx].backupCell)) {
                            continue;
                        }
                    }
                }
            }
            TileTouch(stroke, layer, gridPos, TileTexel(std::floor(minX), originX), TileTexel(std::floor(minY), originY),
                      TileTexel(std::ceil(maxX), originX), TileTexel(std::ceil(maxY), originY), 0, create);
        }
    }
}

// The rectangle from the first point to `point` replaces the stroke's dab(s). Where the last one was is recomputed
// too, so shrinking it puts back what it had covered.
void RectSet(StrokeState& stroke, StrokePoint point) noexcept {
    ZoneScopedN("RectSet");
    if (!stroke.symmetries.empty()) {
        ContoursTouch(stroke, 0);
        stroke.dabs.clear();
        const std::array<std::pair<double, double>, 4> quad = {{
            {stroke.first.x, stroke.first.y},
            {point.x, stroke.first.y},
            {point.x, point.y},
            {stroke.first.x, point.y},
        }};
        ContoursEmit(stroke, quad);
        ContoursTouch(stroke, 0);
        return;
    }
    const auto local = [](double pos, TileAxis origin) {
        return static_cast<float>(pos - (static_cast<double>(origin) * kTileSize));
    };
    const StrokeDab dab{
        .x = local(std::min(stroke.first.x, point.x), stroke.origin.x),
        .y = local(std::min(stroke.first.y, point.y), stroke.origin.y),
        .radius = 0.0f,
        .width = static_cast<float>(std::abs(point.x - stroke.first.x)),
        .height = static_cast<float>(std::abs(point.y - stroke.first.y)),
        .inputs = {},
        .params = {},
    };
    const bool classifySel =
        stroke.layer == gAppState.canvases[stroke.canvas].selection && stroke.mode != StrokeMode::Exclude;
    const auto touchBox = [&](float minX, float minY, float maxX, float maxY) {
        if (classifySel) {
            SelectionRectBoxTouch(stroke, dab, minX, minY, maxX, maxY, StrokeCreates(stroke.mode));
        } else {
            BoxTouch(stroke, stroke.layer, minX, minY, maxX, maxY, 0, StrokeCreates(stroke.mode));
        }
    };
    // The edge is antialiased over a texel each side.
    if (!stroke.dabs.empty()) {
        const StrokeDab last = stroke.dabs.front();
        stroke.dabs.front() = dab;
        touchBox(last.x - 1.0f, last.y - 1.0f, last.x + last.width + 1.0f, last.y + last.height + 1.0f);
    } else {
        stroke.dabs.push_back(dab);
    }
    touchBox(dab.x - 1.0f, dab.y - 1.0f, dab.x + dab.width + 1.0f, dab.y + dab.height + 1.0f);
}

// One stamp for the whole fill, at the stroke's latest local-peak inputs: its radius is how far in from the edge the
// brush reaches.
StrokeDab FillStamp(StrokeState& stroke) noexcept {
    MdslDab inputs = stroke.fillInputs;
    inputs.random = StampRandom(stroke.seed, 0);
    const StrokeStamp stamp =
        StrokeStampAt(gAppState.tools.shaders[stroke.shader].brush, stroke.brush, stroke.curves, inputs);
    return StrokeDab{
        .x = 0.0f,
        .y = 0.0f,
        .radius = stamp.radius,
        .width = 0.0f,
        .height = 0.0f,
        .inputs = inputs,
        .params = stamp.params,
    };
}

// The fill's corners' box and a texel around: the brush stops at the shape's edge. Fewer than 3 corners cover nothing.
void FillTouch(StrokeState& stroke) noexcept {
    ContoursTouch(stroke, 1);
}

// A corner in canvas units from the stroke's origin tile.
StrokeDab FillCorner(const StrokeState& stroke, double x, double y) noexcept {
    return StrokeDab{
        .x = static_cast<float>(x - (static_cast<double>(stroke.origin.x) * kTileSize)),
        .y = static_cast<float>(y - (static_cast<double>(stroke.origin.y) * kTileSize)),
        .radius = 0.0f,
        .width = 0.0f,
        .height = 0.0f,
        .inputs = {},
        .params = {},
    };
}

// The stamp follows the inputs, so every move recomputes the whole shape, and where it was so shrinking puts back what
// it had covered. A lasso takes the point as a corner kStrokeLassoSpacing screen pixels past the last one.
void FillTo(StrokeState& stroke, StrokePoint point) noexcept {
    ZoneScopedN("FillTo");
    FillTouch(stroke);
    const MdslDab prev = stroke.inputs;
    stroke.inputs = InputsAt(stroke, point);
    StrokeFillInputsUpdate(stroke.fillInputs, prev, stroke.inputs);
    stroke.last = point;
    if (stroke.shape == StrokeShape::FillRect) {
        const StrokePoint& first = stroke.first;
        stroke.dabs.resize(1);
        const std::array<std::pair<double, double>, 4> quad = {{
            {first.x, first.y},
            {point.x, first.y},
            {point.x, point.y},
            {first.x, point.y},
        }};
        ContoursEmit(stroke, quad);
    } else {
        const double zoom = std::abs(gAppState.canvasViews[stroke.view].viewport.zoomX);
        if (!stroke.symmetries.empty()) {
            if (stroke.polygon.empty()
                || (stroke.polygon.size() < kStrokeLassoPointsMax
                    && std::hypot(point.x - stroke.polygon.back().first, point.y - stroke.polygon.back().second) * zoom
                           >= kStrokeLassoSpacing)) {
                stroke.polygon.emplace_back(point.x, point.y);
                stroke.dabs.resize(1);
                ContoursEmit(stroke, stroke.polygon);
            }
        } else {
            const StrokeDab corner = FillCorner(stroke, point.x, point.y);
            const StrokeDab& last = stroke.dabs.back();
            if (stroke.dabs.size() <= kStrokeLassoPointsMax
                && std::hypot(corner.x - last.x, corner.y - last.y) * zoom >= kStrokeLassoSpacing) {
                stroke.dabs.push_back(corner);
            }
        }
    }
    stroke.dabs.front() = FillStamp(stroke);
    FillTouch(stroke);
}

void LiquifyEmitDab(StrokeState& stroke, float localX, float localY, float dx, float dy, float strength) noexcept {
    if (stroke.liquifyDabs.size() >= kLiquifyDabsMax) {
        return;
    }
    const float radius = std::clamp(stroke.liquifyRadius, kLiquifyRadiusMin, kLiquifyRadiusMax);
    const float maxDisp = radius * 0.45f;
    const float dispLen = std::hypot(dx, dy);
    if (dispLen > maxDisp && dispLen > 1e-4f) {
        const float scale = maxDisp / dispLen;
        dx *= scale;
        dy *= scale;
    }
    stroke.liquifyDabs.push_back(LiquifyDab{
        .x = localX,
        .y = localY,
        .dx = dx,
        .dy = dy,
        .radius = radius,
        .strength = std::clamp(strength, 0.01f, 1.0f),
        .hardness = std::clamp(stroke.liquifyHardness, 0.0f, 1.0f),
        .mode = std::to_underlying(stroke.liquifyMode),
    });
    const float reach = (radius * 1.25f) + 2.0f;
    for (const Layer layer : stroke.layers) {
        BoxTouch(stroke, layer, localX - reach, localY - reach, localX + reach, localY + reach, 0, true);
    }
}

void LiquifyTo(StrokeState& stroke, StrokePoint point) noexcept {
    const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
    const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
    const double dx = point.x - stroke.last.x;
    const double dy = point.y - stroke.last.y;
    const double dist = std::hypot(dx, dy);
    const float pressure = std::clamp(point.pressure, 0.15f, 1.0f);
    const float strength = stroke.liquifyStrength * pressure;
    const double step = std::max(static_cast<double>(stroke.liquifyRadius) * 0.2, 2.0);
    if (stroke.liquifyMode == LiquifyMode::Push) {
        if (dist < 0.5) {
            return;
        }
        const int steps = std::clamp(static_cast<int>(std::ceil(dist / step)), 1, 32);
        const float subDx = static_cast<float>((dx / static_cast<double>(steps)) * static_cast<double>(strength));
        const float subDy = static_cast<float>((dy / static_cast<double>(steps)) * static_cast<double>(strength));
        for (int i = 1; i <= steps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(steps);
            const auto lx = static_cast<float>((stroke.last.x + (dx * t)) - originX);
            const auto ly = static_cast<float>((stroke.last.y + (dy * t)) - originY);
            LiquifyEmitDab(stroke, lx, ly, subDx, subDy, strength);
        }
    } else if (dist >= step * 0.5) {
        const int steps = std::clamp(static_cast<int>(std::ceil(dist / step)), 1, 16);
        for (int i = 1; i <= steps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(steps);
            const auto lx = static_cast<float>((stroke.last.x + (dx * t)) - originX);
            const auto ly = static_cast<float>((stroke.last.y + (dy * t)) - originY);
            LiquifyEmitDab(stroke, lx, ly, 0.0f, 0.0f, strength);
        }
    }
    stroke.last = point;
}

void TransformTouchBounds(StrokeState& stroke, const SelectionBounds& box) noexcept {
    const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
    const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
    const Layer selection = gAppState.canvases[stroke.canvas].selection;
    const auto touchLayer = [&](Layer layer) noexcept {
        BoxTouch(stroke, layer, static_cast<float>(box.minX - 1.0 - originX),
                 static_cast<float>(box.minY - 1.0 - originY), static_cast<float>(box.maxX + 1.0 - originX),
                 static_cast<float>(box.maxY + 1.0 - originY), 0, true);
    };
    for (const Layer layer : stroke.layers) {
        touchLayer(layer);
    }
    if (selection != kLayerInvalid) {
        touchLayer(selection);
    }
}

// Where the pixels lifted from under the selection's bounds land through `transform`, and a texel around for the
// filtering, in canvas units from the stroke's origin tile: recomputed in the layer and in the selection.
void TransformTouch(StrokeState& stroke, const StrokeTransform& transform) noexcept {
    const SelectionBounds& source = stroke.selectionBefore;
    const SelectionBounds box = StrokeTransformBounds(transform, SelectionBounds{
                                                                     .minX = source.minX - 1.0,
                                                                     .minY = source.minY - 1.0,
                                                                     .maxX = source.maxX + 1.0,
                                                                     .maxY = source.maxY + 1.0,
                                                                 });
    TransformTouchBounds(stroke, box);
}

// Sets a selection tile directly to an immutable constant cell (kSelectionCellSolid or kSelectionCellClear) with zero
// VRAM allocation and zero GPU dispatch. Returns false only if an existing tile is still unloaded on disk (caller
// falls back to TileTouch).
[[nodiscard]] bool SelectionTileSetConstant(StrokeState& stroke, TileGridPos gridPos,
                                            TileAtlasCell constantCell) noexcept {
    ZoneScopedN("SelectionTileSetConstant");
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    const Layer layer = canvas.selection;
    const TileKey key = TileKeyMake(layer, 0, gridPos);
    std::uint32_t strokeIndex = StrokeTileFindIndex(stroke, key);
    auto found = canvas.tileIndices.find(key);
    if (strokeIndex == kStrokeTileInvalid) {
        if (found == canvas.tileIndices.end()) {
            if (constantCell == kSelectionCellClear) {
                return true;
            }
            TileState& tileState = TileInsert(canvas, key, constantCell);
            tileState.flags = TileFlags::Loaded | TileFlags::Editable | TileFlags::Modified;
            tileState.visibleFrame = gAppState.frame;
            strokeIndex = static_cast<std::uint32_t>(stroke.tiles.size());
            stroke.tiles.push_back(StrokeTile{
                .key = key,
                .touched = ~std::uint64_t{0},
                .firstDab = 0,
                .cell = constantCell,
                .backupCell = kSelectionCellClear,
                .dirtyMinX = kTileSize,
                .dirtyMinY = kTileSize,
                .dirtyMaxX = 0,
                .dirtyMaxY = 0,
                .backedUp = true,
            });
            StrokeTileChunkInsert(stroke, key, strokeIndex);
            canvas.modified = true;
            return true;
        }
        TileState& tileState = canvas.tiles[found->second];
        if (tileState.cell == constantCell) {
            return true;
        }
        if (tileState.cell == kTileAtlasCellInvalid) {
            return false;
        }
        // Zero-copy backup: hand the existing cell directly to backupCell and point the tile at the constant slice.
        std::erase(canvas.creates, key);
        const TileAtlasCell oldCell = tileState.cell;
        TileAtlasCellOwn(oldCell, kCanvasInvalid, key);
        tileState.cell = constantCell;
        tileState.flags = (tileState.flags | TileFlags::Loaded | TileFlags::Editable | TileFlags::Modified)
                        & ~TileFlags::CachedDisk;
        tileState.visibleFrame = gAppState.frame;
        ++tileState.edits;
        strokeIndex = static_cast<std::uint32_t>(stroke.tiles.size());
        stroke.tiles.push_back(StrokeTile{
            .key = key,
            .touched = ~std::uint64_t{0},
            .firstDab = 0,
            .cell = constantCell,
            .backupCell = oldCell,
            .dirtyMinX = kTileSize,
            .dirtyMinY = kTileSize,
            .dirtyMaxX = 0,
            .dirtyMaxY = 0,
            .backedUp = true,
        });
        StrokeTileChunkInsert(stroke, key, strokeIndex);
        canvas.modified = true;
        return true;
    }
    StrokeTile& tile = stroke.tiles[strokeIndex];
    if (tile.cell == kTileAtlasCellInvalid || found == canvas.tileIndices.end()) {
        return false;
    }
    TileState& tileState = canvas.tiles[found->second];
    if (tile.cell == constantCell) {
        tile.dirtyMinX = kTileSize;
        tile.dirtyMinY = kTileSize;
        tile.dirtyMaxX = 0;
        tile.dirtyMaxY = 0;
        return true;
    }
    if (!TileAtlasCellIsConstant(tile.cell)) {
        if (!tile.backedUp) {
            // Original pixels are still in tile.cell; swap it into backupCell and free the unused backup allocation.
            if (tile.backupCell != kTileAtlasCellInvalid) {
                TileAtlasCellFree(tile.backupCell);
            }
            tile.backupCell = tile.cell;
            TileAtlasCellOwn(tile.backupCell, kCanvasInvalid, key);
            tile.backedUp = true;
        } else {
            TileAtlasCellFree(tile.cell);
        }
    }
    std::erase(canvas.creates, key);
    tileState.cell = constantCell;
    tile.cell = constantCell;
    tile.touched = ~std::uint64_t{0};
    tile.dirtyMinX = kTileSize;
    tile.dirtyMinY = kTileSize;
    tile.dirtyMaxX = 0;
    tile.dirtyMaxY = 0;
    tileState.flags = (tileState.flags | TileFlags::Loaded | TileFlags::Editable | TileFlags::Modified)
                    & ~TileFlags::CachedDisk;
    ++tileState.edits;
    canvas.modified = true;
    return true;
}

// Nonzero winding number of `pos` against the closed lasso polygon in `dabs` (in stroke-local canvas coordinates).
[[nodiscard]] int LassoWindingAt(std::span<const StrokeDab> dabs, float px, float py) noexcept {
    int winding = 0;
    float ax = dabs.back().x;
    float ay = dabs.back().y;
    for (const StrokeDab& b : dabs) {
        if (ay <= py) {
            if (b.y > py && (((b.x - ax) * (py - ay)) - ((px - ax) * (b.y - ay))) > 0.0f) {
                ++winding;
            }
        } else if (b.y <= py && (((b.x - ax) * (py - ay)) - ((px - ax) * (b.y - ay))) < 0.0f) {
            --winding;
        }
        ax = b.x;
        ay = b.y;
    }
    return winding;
}

// True when any edge of `dabs` has its AABB overlapping [rx0, rx1] x [ry0, ry1].
[[nodiscard]] bool LassoEdgesOverlapRect(std::span<const StrokeDab> dabs, float rx0, float ry0, float rx1,
                                         float ry1) noexcept {
    float ax = dabs.back().x;
    float ay = dabs.back().y;
    for (const StrokeDab& b : dabs) {
        if (std::max(ax, b.x) >= rx0 && std::min(ax, b.x) <= rx1 && std::max(ay, b.y) >= ry0
            && std::min(ay, b.y) <= ry1) {
            return true;
        }
        ax = b.x;
        ay = b.y;
    }
    return false;
}

// Every tile of `layer` that intersects the triangle (ax, ay)-(bx, by)-(cx, cy) padded by 1.5 texels (in canvas units
// from the stroke's origin tile) takes in its texels inside the triangle's padded AABB. Iterates in 8x8 tile chunks
// and classifies edge-free selection tiles on CPU as constant solid/clear to skip GPU dispatches and VRAM allocations.
void TriangleTouch(StrokeState& stroke, Layer layer, float ax, float ay, float bx, float by, float cx, float cy,
                   std::uint32_t firstDab, bool create) noexcept {
    ZoneScopedN("TriangleTouch");
    constexpr float kPad = 1.5f;
    const float minX = std::min({ax, bx, cx}) - kPad;
    const float minY = std::min({ay, by, cy}) - kPad;
    const float maxX = std::max({ax, bx, cx}) + kPad;
    const float maxY = std::max({ay, by, cy}) + kPad;
    const auto tileOf = [](float pos) {
        return static_cast<TileAxis>(std::floor(pos / static_cast<float>(kTileSize)));
    };
    float area = ((bx - ax) * (cy - ay)) - ((by - ay) * (cx - ax));
    if (area < 0.0f) {
        std::swap(bx, cx);
        std::swap(by, cy);
        area = -area;
    }
    const bool useSat = area > 1e-4f;
    // Inward edge normals for positively oriented triangle (A->B, B->C, C->A): N = (-dy, dx).
    const float n0x = -(by - ay), n0y = bx - ax;
    const float n1x = -(cy - by), n1y = cx - bx;
    const float n2x = -(ay - cy), n2y = ax - cx;
    const auto rectOutsideEdge = [](float ux, float uy, float nx, float ny, float rx0, float ry0, float rx1,
                                    float ry1) noexcept {
        const float px = nx >= 0.0f ? rx1 : rx0;
        const float py = ny >= 0.0f ? ry1 : ry0;
        return ((nx * (px - ux)) + (ny * (py - uy))) < 0.0f;
    };
    const auto rectOutsideTri = [&](float rx0, float ry0, float rx1, float ry1) noexcept {
        return useSat
            && (rectOutsideEdge(ax, ay, n0x, n0y, rx0, ry0, rx1, ry1)
                || rectOutsideEdge(bx, by, n1x, n1y, rx0, ry0, rx1, ry1)
                || rectOutsideEdge(cx, cy, n2x, n2y, rx0, ry0, rx1, ry1));
    };

    const CanvasState& canvas = gAppState.canvases[stroke.canvas];
    const bool classifySelection = layer == canvas.selection && stroke.shape == StrokeShape::Lasso
                                && stroke.symmetries.empty() && stroke.dabs.size() >= 3
                                && stroke.mode != StrokeMode::Exclude;

    const TileAxis tileMinX = tileOf(minX);
    const TileAxis tileMaxX = tileOf(maxX);
    const TileAxis tileMinY = tileOf(minY);
    const TileAxis tileMaxY = tileOf(maxY);
    const TileAxis chunkMinX = tileMinX >> 3;
    const TileAxis chunkMaxX = tileMaxX >> 3;
    const TileAxis chunkMinY = tileMinY >> 3;
    const TileAxis chunkMaxY = tileMaxY >> 3;

    for (TileAxis chunkY = chunkMinY; chunkY <= chunkMaxY; ++chunkY) {
        const TileAxis cy0 = std::max(chunkY * 8, tileMinY);
        const TileAxis cy1 = std::min((chunkY * 8) + 7, tileMaxY);
        for (TileAxis chunkX = chunkMinX; chunkX <= chunkMaxX; ++chunkX) {
            const TileAxis cx0 = std::max(chunkX * 8, tileMinX);
            const TileAxis cx1 = std::min((chunkX * 8) + 7, tileMaxX);
            if (rectOutsideTri(static_cast<float>(cx0 * kTileSize) - kPad,
                               static_cast<float>(cy0 * kTileSize) - kPad,
                               static_cast<float>((cx1 + 1) * kTileSize) + kPad,
                               static_cast<float>((cy1 + 1) * kTileSize) + kPad)) {
                continue;
            }
            for (TileAxis y = cy0; y <= cy1; ++y) {
                for (TileAxis x = cx0; x <= cx1; ++x) {
                    const TileAxis originX = x * kTileSize;
                    const TileAxis originY = y * kTileSize;
                    const float rx0 = static_cast<float>(originX) - kPad;
                    const float ry0 = static_cast<float>(originY) - kPad;
                    const float rx1 = static_cast<float>(originX + kTileSize) + kPad;
                    const float ry1 = static_cast<float>(originY + kTileSize) + kPad;
                    if (rectOutsideTri(rx0, ry0, rx1, ry1)) {
                        continue;
                    }
                    const TileGridPos gridPos{.x = stroke.origin.x + x, .y = stroke.origin.y + y};
                    if (classifySelection) {
                        const TileKey key = TileKeyMake(layer, 0, gridPos);
                        const std::uint32_t existingIdx = StrokeTileFindIndex(stroke, key);
                        // Fast discard: Paint on already-solid tile or Erase/Intersect on empty tile is a no-op.
                        if (existingIdx == kStrokeTileInvalid) {
                            const auto found = canvas.tileIndices.find(key);
                            if (stroke.mode == StrokeMode::Paint && found != canvas.tileIndices.end()
                                && canvas.tiles[found->second].cell == kSelectionCellSolid) {
                                continue;
                            }
                            if ((stroke.mode == StrokeMode::Erase || stroke.mode == StrokeMode::Intersect)
                                && found == canvas.tileIndices.end()) {
                                continue;
                            }
                        }
                        if (!LassoEdgesOverlapRect(stroke.dabs, rx0, ry0, rx1, ry1)) {
                            const bool inside =
                                LassoWindingAt(stroke.dabs, static_cast<float>(originX) + (kTileSize * 0.5f),
                                               static_cast<float>(originY) + (kTileSize * 0.5f))
                                != 0;
                            if (stroke.mode == StrokeMode::Paint) {
                                if (inside && SelectionTileSetConstant(stroke, gridPos, kSelectionCellSolid)) {
                                    continue;
                                }
                                if (!inside) {
                                    if (existingIdx == kStrokeTileInvalid) {
                                        continue;
                                    }
                                    if (TileAtlasCellIsConstant(stroke.tiles[existingIdx].backupCell)
                                        && SelectionTileSetConstant(stroke, gridPos,
                                                                    stroke.tiles[existingIdx].backupCell)) {
                                        continue;
                                    }
                                }
                            } else if (stroke.mode == StrokeMode::Replace) {
                                if (SelectionTileSetConstant(stroke, gridPos,
                                                             inside ? kSelectionCellSolid : kSelectionCellClear)) {
                                    continue;
                                }
                            } else if (stroke.mode == StrokeMode::Erase) {
                                if (inside && SelectionTileSetConstant(stroke, gridPos, kSelectionCellClear)) {
                                    continue;
                                }
                                if (!inside) {
                                    if (existingIdx == kStrokeTileInvalid) {
                                        continue;
                                    }
                                    if (TileAtlasCellIsConstant(stroke.tiles[existingIdx].backupCell)
                                        && SelectionTileSetConstant(stroke, gridPos,
                                                                    stroke.tiles[existingIdx].backupCell)) {
                                        continue;
                                    }
                                }
                            } else if (stroke.mode == StrokeMode::Intersect) {
                                if (!inside && SelectionTileSetConstant(stroke, gridPos, kSelectionCellClear)) {
                                    continue;
                                }
                                if (inside) {
                                    if (existingIdx == kStrokeTileInvalid) {
                                        continue;
                                    }
                                    if (TileAtlasCellIsConstant(stroke.tiles[existingIdx].backupCell)
                                        && SelectionTileSetConstant(stroke, gridPos,
                                                                    stroke.tiles[existingIdx].backupCell)) {
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                    TileTouch(stroke, layer, gridPos, TileTexel(std::floor(minX), originX),
                              TileTexel(std::floor(minY), originY), TileTexel(std::ceil(maxX), originX),
                              TileTexel(std::ceil(maxY), originY), firstDab, create);
                }
            }
        }
    }
}

// A lasso point is a dab, the polygon's next corner. Only the triangle between the last point, it and the first, where
// the polygon closed before, changes: the tiles that triangle reaches (a texel wider) are recomputed.
void LassoAdd(StrokeState& stroke, StrokePoint point) noexcept {
    if (!stroke.symmetries.empty()) {
        ContoursTouch(stroke, 0);
        stroke.polygon.emplace_back(point.x, point.y);
        stroke.dabs.clear();
        ContoursEmit(stroke, stroke.polygon);
        stroke.last = point;
        ContoursTouch(stroke, 0);
        return;
    }
    stroke.dabs.push_back(StrokeDab{
        .x = static_cast<float>(point.x - (static_cast<double>(stroke.origin.x) * kTileSize)),
        .y = static_cast<float>(point.y - (static_cast<double>(stroke.origin.y) * kTileSize)),
        .radius = 0.0f,
        .width = 0.0f,
        .height = 0.0f,
        .inputs = {},
        .params = {},
    });
    stroke.last = point;
    if (stroke.dabs.size() < 3) {
        return;
    }
    const StrokeDab& first = stroke.dabs.front();
    const StrokeDab& last = stroke.dabs[stroke.dabs.size() - 2];
    const StrokeDab& added = stroke.dabs.back();
    TriangleTouch(stroke, stroke.layer, first.x, first.y, last.x, last.y, added.x, added.y, 0,
                  StrokeCreates(stroke.mode));
}

// Steps dabs along the straight segment from `stroke.last` to `point`.
void StrokeSegment(StrokeState& stroke, const StrokePoint& point) noexcept {
    const StrokePoint from = stroke.last;
    const MdslDab before = stroke.inputs;
    const MdslDab after = InputsAt(stroke, point);
    const double length = std::hypot(point.x - from.x, point.y - from.y);
    double along = stroke.toNextDab;
    while (along <= length) {
        const double t = length > 0.0 ? along / length : 0.0;
        const auto at = static_cast<float>(t);
        const MdslDab inputs{
            .pressure = std::lerp(before.pressure, after.pressure, at),
            .tiltX = std::lerp(before.tiltX, after.tiltX, at),
            .tiltY = std::lerp(before.tiltY, after.tiltY, at),
            .velocityX = std::lerp(before.velocityX, after.velocityX, at),
            .velocityY = std::lerp(before.velocityY, after.velocityY, at),
            .directionX = after.directionX,
            .directionY = after.directionY,
            .random = 0.0f,
            .along = before.along + static_cast<float>(along),
            .time = std::lerp(before.time, after.time, at),
        };
        along += DabAdd(stroke, std::lerp(from.x, point.x, t), std::lerp(from.y, point.y, t), inputs);
    }
    stroke.toNextDab = static_cast<float>(along - length);
    stroke.last = point;
    stroke.inputs = after;
}

[[nodiscard]] double StrokeViewZoom(const StrokeState& stroke) noexcept {
    if (stroke.view == kCanvasViewInvalid) {
        return 1.0;
    }
    const double zoom = std::abs(gAppState.canvasViews[stroke.view].viewport.zoomX);
    return zoom > 0.0 ? zoom : 1.0;
}

// Mirrors `neighbor` across `endpoint`, so an end segment starts or finishes along its chord.
[[nodiscard]] StrokePoint KnotReflect(const StrokePoint& endpoint, const StrokePoint& neighbor) noexcept {
    StrokePoint reflected = endpoint;
    reflected.x = (2.0 * endpoint.x) - neighbor.x;
    reflected.y = (2.0 * endpoint.y) - neighbor.y;
    return reflected;
}

void StrokeSplineSegment(StrokeState& stroke, const StrokePoint& p0, const StrokePoint& p1, const StrokePoint& p2,
                         const StrokePoint& p3, double zoom) noexcept {
    const double chordDips = std::hypot(p2.x - p1.x, p2.y - p1.y) * zoom;
    const int steps =
        std::clamp(static_cast<int>(std::ceil(chordDips / kStrokeSplineStepDips)), 1, kStrokeSplineStepsMax);
    const float tension = std::min(stroke.smoothing, 1.0f);
    for (int i = 1; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        StrokeSegment(stroke, StrokeCatmullRomAt(p0, p1, p2, p3, t, tension));
    }
}

// Advances the 3-knot window by `knot`, drawing the segment before the lookahead knot once 3 knots are known.
void StrokeKnotPush(StrokeState& stroke, const StrokePoint& knot, double zoom) noexcept {
    if (stroke.knotCount == 1) {
        stroke.knots[1] = knot;
        stroke.knotCount = 2;
        return;
    }
    if (stroke.knotCount == 2) {
        stroke.knots[2] = knot;
        stroke.knotCount = 3;
        StrokeSplineSegment(stroke, KnotReflect(stroke.knots[0], stroke.knots[1]), stroke.knots[0], stroke.knots[1],
                            stroke.knots[2], zoom);
        return;
    }
    StrokeSplineSegment(stroke, stroke.knots[0], stroke.knots[1], stroke.knots[2], knot, zoom);
    stroke.knots[0] = stroke.knots[1];
    stroke.knots[1] = stroke.knots[2];
    stroke.knots[2] = knot;
}

} // namespace

void StrokeBegin(const StrokeBeginInfo& beginInfo) noexcept {
    ZoneScopedN("StrokeBegin");
    StrokeState& stroke = gAppState.stroke;
    MIDORI_ASSERT(stroke.canvas == kCanvasInvalid, "stroke began over another");
    stroke.brush = beginInfo.brush;
    stroke.shader = beginInfo.shader;
    BrushCurvesBake(stroke.brush, stroke.curves);
    stroke.color = beginInfo.color;
    stroke.first = beginInfo.point;
    stroke.last = beginInfo.point;
    stroke.filtered = beginInfo.point;
    stroke.tail = beginInfo.point;
    stroke.knots = {beginInfo.point, {}, {}};
    stroke.knotCount = 1;
    stroke.smoothing = std::clamp(beginInfo.smoothing, 0.0f, kToolSmoothingMax);
    stroke.smoothingTail = std::clamp(beginInfo.smoothingTail, 0.0f, 1.0f);
    stroke.inputs = MdslDab{
        .pressure = beginInfo.point.pressure,
        .tiltX = beginInfo.point.tiltX,
        .tiltY = beginInfo.point.tiltY,
        .velocityX = 0.0f,
        .velocityY = 0.0f,
        .directionX = 1.0f,
        .directionY = 0.0f,
        .random = 0.0f,
        .along = 0.0f,
        .time = 0.0f,
    };
    stroke.fillInputs = stroke.inputs;
    stroke.toNextDab = 0.0f;
    stroke.seed = static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    stroke.stamps = 0;
    stroke.origin = TileGridPos{.x = static_cast<TileAxis>(std::floor(beginInfo.point.x / kTileSize)),
                                .y = static_cast<TileAxis>(std::floor(beginInfo.point.y / kTileSize))};
    stroke.layer = beginInfo.layer;
    stroke.canvas = gAppState.canvasViews[beginInfo.view].canvas;
    stroke.view = beginInfo.view;
    stroke.mode = beginInfo.mode;
    stroke.blendMode = beginInfo.blendMode;
    stroke.shape = beginInfo.shape;
    stroke.liquifyMode = beginInfo.liquifyMode;
    stroke.liquifyRadius = beginInfo.liquifyRadius;
    stroke.liquifyStrength = beginInfo.liquifyStrength;
    stroke.liquifyHardness = beginInfo.liquifyHardness;
    stroke.liquifyDabs.clear();
    stroke.transform = {};
    stroke.transformApplied = {};
    stroke.warp = {};
    stroke.warpApplied = {};
    stroke.transformDirty = false;
    stroke.colorAdjust = {};
    stroke.ended = false;
    stroke.discard = false;
    const CanvasState& canvas = gAppState.canvases[stroke.canvas];
    stroke.layers = beginInfo.layers.empty() ? std::vector<Layer>{beginInfo.layer} : beginInfo.layers;
    stroke.selectionBefore = canvas.selectionBounds;
    stroke.symmetries.clear();
    stroke.polygon.clear();
    if (stroke.shape != StrokeShape::Transform && stroke.shape != StrokeShape::ColorAdjust
        && stroke.shape != StrokeShape::Liquify && canvas.symmetryEnabled) {
        RulerSymmetryCollect(canvas.rulers, stroke.symmetries);
    }
    if (stroke.shape == StrokeShape::Liquify) {
        if (stroke.liquifyMode != LiquifyMode::Push) {
            const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
            const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
            const float pressure = std::clamp(beginInfo.point.pressure, 0.15f, 1.0f);
            LiquifyEmitDab(stroke, static_cast<float>(beginInfo.point.x - originX),
                           static_cast<float>(beginInfo.point.y - originY), 0.0f, 0.0f,
                           stroke.liquifyStrength * pressure);
        }
        return;
    }
    if (stroke.shape == StrokeShape::Transform || stroke.shape == StrokeShape::ColorAdjust) {
        const SelectionBounds& source = stroke.selectionBefore;
        const auto tileOf = [](double pos) {
            return static_cast<TileAxis>(std::floor(pos / kTileSize));
        };
        const TileAxis minTileX = tileOf(source.minX - 1.0);
        const TileAxis maxTileX = tileOf(source.maxX + 1.0);
        const TileAxis minTileY = tileOf(source.minY - 1.0);
        const TileAxis maxTileY = tileOf(source.maxY + 1.0);
        const bool includeSelection = stroke.shape == StrokeShape::Transform;
        std::vector<TileKey> lifted;
        for (const TileState& tile : canvas.tiles) {
            const Layer layer = TileKeyLayer(tile.key);
            const TileGridPos gridPos = TileKeyGridPos(tile.key);
            const bool isTarget = std::ranges::contains(stroke.layers, layer);
            if ((isTarget || (includeSelection && layer == canvas.selection)) && TileKeyMip(tile.key) == 0
                && gridPos.x >= minTileX && gridPos.x <= maxTileX
                && gridPos.y >= minTileY && gridPos.y <= maxTileY) {
                lifted.push_back(tile.key);
            }
        }
        // Touching may create tiles, which moves `canvas.tiles`.
        for (const TileKey key : lifted) {
            TileTouch(stroke, TileKeyLayer(key), TileKeyGridPos(key), 0, 0, kTileSize, kTileSize, 0, false);
        }
        return;
    }
    if (stroke.mode == StrokeMode::Replace || stroke.mode == StrokeMode::Intersect) {
        std::vector<TileGridPos> existing;
        for (const TileState& tile : canvas.tiles) {
            if (TileKeyLayer(tile.key) == stroke.layer && TileKeyMip(tile.key) == 0) {
                existing.push_back(TileKeyGridPos(tile.key));
            }
        }
        // Touching may create tiles, which moves `canvas.tiles`.
        for (const TileGridPos gridPos : existing) {
            if (stroke.layer == canvas.selection && SelectionTileSetConstant(stroke, gridPos, kSelectionCellClear)) {
                continue;
            }
            TileTouch(stroke, stroke.layer, gridPos, 0, 0, kTileSize, kTileSize, 0, false);
        }
    }
    if (stroke.shape == StrokeShape::Brush) {
        stroke.toNextDab = DabAdd(stroke, beginInfo.point.x, beginInfo.point.y, stroke.inputs);
    } else if (stroke.shape == StrokeShape::Lasso) {
        LassoAdd(stroke, beginInfo.point);
    } else if (stroke.shape == StrokeShape::FillRect || stroke.shape == StrokeShape::FillLasso) {
        stroke.dabs.push_back(FillStamp(stroke));
        if (stroke.shape == StrokeShape::FillLasso) {
            if (!stroke.symmetries.empty()) {
                stroke.polygon.emplace_back(beginInfo.point.x, beginInfo.point.y);
                ContoursEmit(stroke, stroke.polygon);
            } else {
                stroke.dabs.push_back(FillCorner(stroke, beginInfo.point.x, beginInfo.point.y));
            }
        }
    }
}

void StrokeTo(StrokePoint point) noexcept {
    ZoneScopedN("StrokeTo");
    StrokeState& stroke = gAppState.stroke;
    MIDORI_ASSERT(stroke.canvas != kCanvasInvalid && !stroke.ended, "no stroke to extend");
    if (stroke.shape == StrokeShape::Liquify) {
        LiquifyTo(stroke, point);
        return;
    }
    if (stroke.shape == StrokeShape::Rect) {
        RectSet(stroke, point);
        stroke.last = point;
        return;
    }
    if (stroke.shape == StrokeShape::FillRect || stroke.shape == StrokeShape::FillLasso) {
        FillTo(stroke, point);
        return;
    }
    if (stroke.shape == StrokeShape::Lasso) {
        const double zoom = std::abs(gAppState.canvasViews[stroke.view].viewport.zoomX);
        const std::size_t count = stroke.symmetries.empty() ? stroke.dabs.size() : stroke.polygon.size();
        if (count < kStrokeLassoPointsMax
            && std::hypot(point.x - stroke.last.x, point.y - stroke.last.y) * zoom >= kStrokeLassoSpacing) {
            LassoAdd(stroke, point);
        }
        return;
    }
    if (stroke.smoothing <= 0.0f) {
        StrokeSegment(stroke, point);
        return;
    }
    stroke.tail = point;
    const double zoom = StrokeViewZoom(stroke);
    const double filterLength =
        std::max(static_cast<double>(stroke.smoothing) - 1.0, 0.0) * kStrokeSmoothingFilterDips / zoom;
    const double distance = std::hypot(point.x - stroke.filtered.x, point.y - stroke.filtered.y);
    const double follow = filterLength > 0.0 ? (1.0 - std::exp(-distance / filterLength)) : 1.0;
    const auto followF = static_cast<float>(follow);
    stroke.filtered = StrokePoint{
        .x = std::lerp(stroke.filtered.x, point.x, follow),
        .y = std::lerp(stroke.filtered.y, point.y, follow),
        .time = point.time,
        .pressure = std::lerp(stroke.filtered.pressure, point.pressure, followF),
        .tiltX = std::lerp(stroke.filtered.tiltX, point.tiltX, followF),
        .tiltY = std::lerp(stroke.filtered.tiltY, point.tiltY, followF),
    };
    const StrokePoint& lastKnot = stroke.knots[stroke.knotCount - 1];
    const double knotSpacing = std::max(1.0, static_cast<double>(stroke.smoothing) * kStrokeSmoothingKnotDips) / zoom;
    if (std::hypot(stroke.filtered.x - lastKnot.x, stroke.filtered.y - lastKnot.y) >= knotSpacing) {
        StrokeKnotPush(stroke, stroke.filtered, zoom);
    }
}

void StrokeQuadTo(std::span<const std::pair<double, double>, 4> corners) noexcept {
    ZoneScopedN("StrokeQuadTo");
    StrokeState& stroke = gAppState.stroke;
    MIDORI_ASSERT(stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape == StrokeShape::Lasso,
                  "no lasso stroke for quad");
    if (!stroke.symmetries.empty()) {
        ContoursTouch(stroke, 0);
        stroke.polygon.assign(corners.begin(), corners.end());
        stroke.dabs.clear();
        ContoursEmit(stroke, stroke.polygon);
        ContoursTouch(stroke, 0);
    } else {
        if (stroke.dabs.size() >= 3) {
            for (std::size_t i = 1; i + 1 < stroke.dabs.size(); ++i) {
                TriangleTouch(stroke, stroke.layer, stroke.dabs[0].x, stroke.dabs[0].y, stroke.dabs[i].x,
                              stroke.dabs[i].y, stroke.dabs[i + 1].x, stroke.dabs[i + 1].y, 0, false);
            }
        }
        stroke.dabs.clear();
        for (const auto& [cx, cy] : corners) {
            stroke.dabs.push_back(StrokeDab{
                .x = static_cast<float>(cx - (static_cast<double>(stroke.origin.x) * kTileSize)),
                .y = static_cast<float>(cy - (static_cast<double>(stroke.origin.y) * kTileSize)),
                .radius = 0.0f,
                .width = 0.0f,
                .height = 0.0f,
                .inputs = {},
                .params = {},
            });
        }
        TriangleTouch(stroke, stroke.layer, stroke.dabs[0].x, stroke.dabs[0].y, stroke.dabs[1].x, stroke.dabs[1].y,
                      stroke.dabs[2].x, stroke.dabs[2].y, 0, StrokeCreates(stroke.mode));
        TriangleTouch(stroke, stroke.layer, stroke.dabs[0].x, stroke.dabs[0].y, stroke.dabs[2].x, stroke.dabs[2].y,
                      stroke.dabs[3].x, stroke.dabs[3].y, 0, StrokeCreates(stroke.mode));
    }
    stroke.last.x = corners[2].first;
    stroke.last.y = corners[2].second;
}

StrokeStamp StrokeStampAt(const MdslBrush& source, const BrushState& brush,
                          std::span<const float, kMdslCurveFloats> curves, const MdslDab& inputs) noexcept {
    StrokeStamp stamp{};
    const std::vector<MdslParam>& params = source.params;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const BrushParam& param = brush.params[i];
        float scale = 1.0f;
        for (std::size_t input = 0; input < kBrushInputCount; ++input) {
            if (BrushParamUses(param, static_cast<BrushInput>(input))) {
                scale *= CurveEval(param.curves[input], BrushInputValue(static_cast<BrushInput>(input), inputs));
            }
        }
        for (std::uint32_t c = 0; c < MdslComponents(params[i].type); ++c) {
            stamp.params[params[i].offset + c] = param.value[c] * scale;
        }
    }
    const MdslStamp result = MdslStampRun(source.stamp, MdslStampInput{
                                                                     .params = stamp.params,
                                                                     .curves = curves,
                                                                     .dab = inputs,
                                                                 });
    // Written so a NaN fails each test and takes the bound.
    stamp.radius = result.radius > 0.0f ? std::min(result.radius, kStrokeStampRadiusMax) : 0.0f;
    stamp.spacing = result.spacing >= kStrokeStampSpacingMin ? result.spacing : kStrokeStampSpacingMin;
    const auto offset = [](float value) {
        return std::isnan(value) ? 0.0f : std::clamp(value, -kStrokeStampOffsetMax, kStrokeStampOffsetMax);
    };
    stamp.offsetX = offset(result.offsetX);
    stamp.offsetY = offset(result.offsetY);
    return stamp;
}

void StrokeTransformTo(const StrokeTransform& transform) noexcept {
    ZoneScopedN("StrokeTransformTo");
    StrokeState& stroke = gAppState.stroke;
    MIDORI_ASSERT(stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape == StrokeShape::Transform,
                  "no transform to move");
    if (stroke.transform == transform && !stroke.warp.active) {
        return;
    }
    stroke.transform = transform;
    stroke.warp.active = false;
    stroke.transformDirty = true;
    gAppState.canvases[stroke.canvas].modified = true;
}

void StrokeWarpTo(const StrokeBezierWarp& warp) noexcept {
    ZoneScopedN("StrokeWarpTo");
    StrokeState& stroke = gAppState.stroke;
    MIDORI_ASSERT(stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape == StrokeShape::Transform,
                  "no transform to warp");
    if (stroke.warp == warp) {
        return;
    }
    stroke.warp = warp;
    stroke.transformDirty = true;
    gAppState.canvases[stroke.canvas].modified = true;
}

void StrokeColorAdjustTo(const ColorAdjustParams& params) noexcept {
    ZoneScopedN("StrokeColorAdjustTo");
    StrokeState& stroke = gAppState.stroke;
    MIDORI_ASSERT(stroke.canvas != kCanvasInvalid && !stroke.ended && stroke.shape == StrokeShape::ColorAdjust,
                  "no color adjust in progress");
    stroke.colorAdjust = params;
    if (params.mode == ColorAdjustMode::Levels) {
        CurveBake(params.curve, std::span<float, kCurveSamples>(stroke.curves.data(), kCurveSamples));
    }
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    for (StrokeTile& tile : stroke.tiles) {
        tile.dirtyMinX = 0;
        tile.dirtyMinY = 0;
        tile.dirtyMaxX = kTileSize;
        tile.dirtyMaxY = kTileSize;
        if (tile.cell != kTileAtlasCellInvalid) {
            if (const auto found = canvas.tileIndices.find(tile.key); found != canvas.tileIndices.end()) {
                ++canvas.tiles[found->second].edits;
                LayerCompositesTouch(canvas, tile.key);
            }
        }
    }
    canvas.modified = true;
}

void StrokeEnd() noexcept {
    ZoneScopedN("StrokeEnd");
    StrokeState& stroke = gAppState.stroke;
    if (!stroke.ended && stroke.shape == StrokeShape::Brush && stroke.smoothing > 0.0f && stroke.smoothingTail > 0.0f
        && stroke.knotCount > 0) {
        const StrokePoint p1 = stroke.last;
        const StrokePoint p2{
            .x = stroke.filtered.x,
            .y = stroke.filtered.y,
            .time = stroke.tail.time,
            .pressure = stroke.tail.pressure,
            .tiltX = stroke.tail.tiltX,
            .tiltY = stroke.tail.tiltY,
        };
        const double chord = std::hypot(p2.x - p1.x, p2.y - p1.y);
        if (chord > 1e-4) {
            const StrokePoint p0 = stroke.knotCount == 3 ? stroke.knots[0] : KnotReflect(p1, p2);
            const double chordDips = chord * static_cast<double>(stroke.smoothingTail) * StrokeViewZoom(stroke);
            const int steps =
                std::clamp(static_cast<int>(std::ceil(chordDips / kStrokeSplineStepDips)), 1, kStrokeSplineStepsMax);
            const float tension = std::min(stroke.smoothing, 1.0f);
            for (int i = 1; i <= steps; ++i) {
                const double t = static_cast<double>(i) / static_cast<double>(steps);
                StrokeSegment(stroke, StrokeCatmullRomTailAt(p0, p1, p2, t, stroke.smoothingTail, tension));
            }
        }
    }
    stroke.ended = true;
    stroke.endFrame = gAppState.frame;
}

void StrokeUpdate() noexcept {
    ZoneScopedN("StrokeUpdate");
    StrokeState& stroke = gAppState.stroke;
    if (stroke.canvas == kCanvasInvalid) {
        return;
    }
    if (stroke.shape == StrokeShape::Transform && stroke.transformDirty) {
        ZoneScopedN("StrokeTransformTouch");
        if (stroke.transform != stroke.transformApplied || stroke.warp != stroke.warpApplied) {
            if (stroke.warpApplied.active) {
                TransformTouchBounds(stroke, StrokeBezierWarpBounds(stroke.warpApplied));
            } else {
                TransformTouch(stroke, stroke.transformApplied);
            }
            stroke.transformApplied = stroke.transform;
            stroke.warpApplied = stroke.warp;
            if (stroke.warpApplied.active) {
                TransformTouchBounds(stroke, StrokeBezierWarpBounds(stroke.warpApplied));
            } else {
                TransformTouch(stroke, stroke.transformApplied);
            }
        }
        stroke.transformDirty = false;
    }
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    bool waiting = false;
    for (StrokeTile& tile : stroke.tiles) {
        if (tile.cell != kTileAtlasCellInvalid) {
            // A tile held from an earlier frame (e.g. transform waiting on a source tile or clipped stroke waiting on
            // its selection mask) may have had its root composite cleared by RecordComposites before it was painted.
            if (StrokeTilePending(tile) && TileKeyLayer(tile.key) != canvas.selection) {
                LayerCompositesTouch(canvas, tile.key);
            }
            continue;
        }
        const auto found = canvas.tileIndices.find(tile.key);
        if (found == canvas.tileIndices.end()) {
            continue;
        }
        TileState& tileState = canvas.tiles[found->second];
        // Wanted every update, so streaming loads it.
        tileState.visibleFrame = gAppState.frame;
        TileAtlasCellMarkVisible(tileState.cell);
        if (tileState.cell != kTileAtlasCellInvalid && HasAnyFlag(tileState.flags, TileFlags::Loaded)) {
            StrokeTileAttach(canvas, tile, tileState, false);
        } else {
            waiting = true;
        }
    }
    // A stroke the selection clips needs its mask tiles too, see RecordStroke.
    if (canvas.selection != kLayerInvalid && stroke.layer != canvas.selection) {
        for (const StrokeTile& tile : stroke.tiles) {
            if (const auto mask = canvas.tileIndices.find(TileKeyMake(canvas.selection, 0, TileKeyGridPos(tile.key)));
                mask != canvas.tileIndices.end()) {
                canvas.tiles[mask->second].visibleFrame = gAppState.frame;
                TileAtlasCellMarkVisible(canvas.tiles[mask->second].cell);
            }
        }
    }
    if (!stroke.ended || std::ranges::any_of(stroke.tiles, StrokeTilePending)) {
        return;
    }
    if (waiting && gAppState.frame - stroke.endFrame < kStrokeWaitUpdates) {
        return;
    }
    // The push frees slots that ops not recorded yet may name, then takes them again.
    if (!gAppState.historyPool.ops.empty()) {
        return;
    }
    if (waiting) {
        MIDORI_LOG_WARN("stroke: tiles not streamed in after {} updates stay unpainted", kStrokeWaitUpdates);
    }
    if (!stroke.discard) {
        HistoryPushStroke(stroke);
    }
    // When a selection stroke leaves the selection empty (e.g. SelectionClear or Replace click), immediately delete
    // fully-archived empty selection tiles instead of keeping them pinned in the tile pool.
    if (stroke.layer == canvas.selection && SelectionEmpty(canvas.selectionBounds)) {
        for (const StrokeTile& tile : stroke.tiles) {
            if (tile.touched != ~std::uint64_t{0} || TileKeyLayer(tile.key) != canvas.selection) {
                continue;
            }
            const Tile empty{
                .canvas = stroke.canvas,
                .mip = 0,
                .layer = canvas.selection,
                .gridPos = TileKeyGridPos(tile.key),
            };
            if (!TileDelete(empty)) {
                MIDORI_LOG_WARN("stroke: empty selection tile {:#018x} not deleted", tile.key);
            }
        }
    }
    StrokeRelease();
}

void StrokeRelease() noexcept {
    ZoneScopedN("StrokeRelease");
    StrokeState& stroke = gAppState.stroke;
    // The GPU may still read a backup in a frame in flight; its next fill is recorded after that frame.
    for (const StrokeTile& tile : stroke.tiles) {
        if (tile.backupCell != kTileAtlasCellInvalid && tile.backupCell != kTileAtlasCellClear
            && tile.backupCell != kSelectionCellClear) {
            TileAtlasCellFree(tile.backupCell);
        }
    }
    stroke.dabs.clear();
    stroke.liquifyDabs.clear();
    stroke.tiles.clear();
    stroke.tileChunkKeys.clear();
    stroke.tileChunks.clear();
    stroke.layers.clear();
    stroke.symmetries.clear();
    stroke.polygon.clear();
    stroke.canvas = kCanvasInvalid;
    stroke.view = kCanvasViewInvalid;
    stroke.ended = false;
    stroke.discard = false;
}

} // namespace Midori
