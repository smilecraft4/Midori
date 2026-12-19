#include "midori/tile.hpp"

#include "midori/app.hpp"
#include "midori/graphics.hpp"
#include "midori/layer.hpp"
#include "midori/log.hpp"

#include <bit>
#include <limits>
#include <optional>
#include <vector>

#include <tracy/Tracy.hpp>

namespace Midori {

namespace {

// Bit i set: the aligned run of `level` starting at Morton block i is free.
[[nodiscard]] std::uint64_t FreeRuns(std::uint64_t used, std::uint8_t level) noexcept {
    const std::uint64_t free1 = ~used;
    if (level == 3) {
        return free1;
    }
    const std::uint64_t pairs = free1 & (free1 >> 1);
    const std::uint64_t free4 = pairs & (pairs >> 2) & 0x1111111111111111;
    if (level == 2) {
        return free4;
    }
    const std::uint64_t run8 = free4 & (free4 >> 4);
    const std::uint64_t free16 = run8 & (run8 >> 8) & 0x0001000100010001;
    if (level == 1) {
        return free16;
    }
    return used == 0 ? 1 : 0;
}

[[nodiscard]] std::uint64_t BlockMask(std::uint8_t block, std::uint8_t level) noexcept {
    const std::uint8_t blocks = TileAtlasLevelBlocks(level);
    return blocks == kTileAtlasBlocks ? ~std::uint64_t{0} : ((std::uint64_t{1} << blocks) - 1) << block;
}

[[nodiscard]] std::uint32_t TileAtlasPageEnd() noexcept {
    return std::uint32_t{gAppState.atlas.count} * kTileAtlasPages;
}

[[nodiscard]] TileAtlasCell TileAtlasCellPlace(TileAtlasPage page, std::uint8_t block, std::uint8_t level,
                                               TileAtlasOwner owner) noexcept {
    TileAtlasState& atlas = gAppState.atlas;
    const std::uint64_t mask = BlockMask(block, level);
    atlas.used[page] |= mask;
    // Newly placed cells start pinned until loaded and persisted (unowned cells stay pinned until freed).
    atlas.pinned[page] |= mask;
    owner.level = level;
    for (std::uint8_t b = block; b < block + TileAtlasLevelBlocks(level); ++b) {
        TileAtlasOwnerAt(atlas, page, b) = owner;
    }
    return TileAtlasCellMake(page, block, level);
}

// Best fit: the fullest page with a free run of the size.
[[nodiscard]] TileAtlasCell TileAtlasCellPlaceFree(std::uint8_t level, TileAtlasOwner owner) noexcept {
    ZoneScopedN("TileAtlasCellPlaceFree");
    const TileAtlasState& atlas = gAppState.atlas;
    std::uint32_t best = kTileAtlasPageMax;
    int bestUsed = -1;
    const std::uint32_t pageEnd = TileAtlasPageEnd();
    const std::uint32_t startPage = owner.canvas == kCanvasInvalid && level == 0 ? 0 : kTileAtlasPageClear + 1;
    for (std::uint32_t page = startPage; page < pageEnd; ++page) {
        const std::uint64_t used = atlas.used[page];
        if (FreeRuns(used, level) != 0) {
            const int pop = std::popcount(used);
            if (pop > bestUsed) {
                best = page;
                bestUsed = pop;
                // Level 0 needs an entire empty page (pop == 0), so the first empty page is already optimal.
                if (level == 0) {
                    break;
                }
            }
        }
    }
    if (best == kTileAtlasPageMax) {
        return kTileAtlasCellInvalid;
    }
    const auto block = static_cast<std::uint8_t>(std::countr_zero(FreeRuns(atlas.used[best], level)));
    return TileAtlasCellPlace(static_cast<TileAtlasPage>(best), block, level, owner);
}

// Resolves `owner` to its TileState in O(1) via the cached `tileIndex`, falling back to `tileIndices` only if the
// tile moved (e.g. swap-and-pop on TileDelete) and updating the cache.
[[nodiscard]] TileState* TileOwnerResolve(TileAtlasOwner& owner) noexcept {
    if (owner.canvas == kCanvasInvalid) {
        return nullptr;
    }
    CanvasState& canvas = gAppState.canvases[owner.canvas];
    if (owner.tileIndex < canvas.tiles.size() && canvas.tiles[owner.tileIndex].key == owner.key) {
        return &canvas.tiles[owner.tileIndex];
    }
    const auto found = canvas.tileIndices.find(owner.key);
    if (found == canvas.tileIndices.end()) {
        return nullptr;
    }
    owner.tileIndex = found->second;
    return &canvas.tiles[found->second];
}

// Eviction tier for Pass 2 (visible tiles): lower tier is evicted first so settled tiles yield VRAM before
// un-mipped roots or zoomed-out mip pyramids.
// 0: non-root layer tile (safely persisted on disk, not in active composite batch)
// 1: settled root mip-0 tile (mips 1..3 already loaded, so evicting it won't re-queue compositeWants)
// 2: un-mipped root mip-0 tile (waiting for TileMipsSchedule)
// 3: root mip-1..3 tile (tiny 1..16 blocks; keeping it prevents zoomed-out re-compositing)
[[nodiscard]] std::uint32_t TileVisibleEvictTier(Canvas canvasId, const TileState& tile) noexcept {
    const CanvasState& canvas = gAppState.canvases[canvasId];
    const Layer root = canvas.layersOrder.back();
    if (TileKeyLayer(tile.key) != root) {
        return 0;
    }
    if (TileKeyMip(tile.key) != 0) {
        return 3;
    }
    return HasAnyFlag(tile.flags, TileFlags::MipsLoaded) ? 1u : 2u;
}

// The eviction score of an aligned run (newest `visibleFrame` for Pass 1, highest `TileVisibleEvictTier` for Pass 2),
// or nothing when one of its owners cannot be evicted or is already >= `bestScore`. Steps over each owner's cell; one
// larger than the run covers all of it.
[[nodiscard]] std::optional<std::uint32_t> TileAtlasRunScore(TileAtlasPage page, std::uint8_t origin,
                                                             std::uint8_t level, std::uint32_t bestScore,
                                                             bool allowVisible) noexcept {
    TileAtlasState& atlas = gAppState.atlas;
    const std::uint64_t used = atlas.used[page];
    std::uint32_t worst = 0;
    const unsigned end = unsigned{origin} + TileAtlasLevelBlocks(level);
    for (unsigned b = origin; b < end;) {
        const std::uint64_t remaining = used >> b;
        if (remaining == 0) {
            break;
        }
        const auto skip = static_cast<unsigned>(std::countr_zero(remaining));
        b += skip;
        if (b >= end) {
            break;
        }
        TileAtlasOwner& owner = TileAtlasOwnerAt(atlas, page, static_cast<std::uint8_t>(b));
        const TileState* tile = TileOwnerResolve(owner);
        if (!tile || !TileEvictable(owner.canvas, *tile, allowVisible)) {
            return std::nullopt;
        }
        const std::uint32_t score = allowVisible ? TileVisibleEvictTier(owner.canvas, *tile) : tile->visibleFrame;
        if (score >= bestScore) {
            return std::nullopt;
        }
        worst = std::max(worst, score);
        b += TileAtlasLevelBlocks(owner.level);
    }
    return worst;
}

// Evicts every owner of the aligned run with the lowest eviction score, then places the cell there.
// Pass 1 evicts only off-screen persisted runs (!visible && !pinned). If Pass 1 finds nothing and `forAction`
// is true, Pass 2 evicts persisted visible non-action runs (!pinned) by tier so Actions always win VRAM over visibility.
[[nodiscard]] TileAtlasCell TileAtlasCellPlaceEvicting(std::uint8_t level, TileAtlasOwner owner,
                                                       bool forAction) noexcept {
    ZoneScopedN("TileAtlasCellPlaceEvicting");
    TileAtlasState& atlas = gAppState.atlas;
    const std::uint8_t blocks = TileAtlasLevelBlocks(level);
    std::uint32_t bestPage = kTileAtlasPageMax;
    std::uint8_t bestOrigin = 0;
    const std::uint32_t pageEnd = TileAtlasPageEnd();

    const auto scanPass = [&](bool allowVisible) {
        constexpr std::uint32_t kEvictSampleMax = 16;
        const std::uint32_t usablePages = pageEnd > (kTileAtlasPageClear + 1) ? pageEnd - (kTileAtlasPageClear + 1) : 0;
        if (usablePages == 0) {
            return;
        }
        const std::uint32_t startOffset =
            (atlas.evictCursor > kTileAtlasPageClear && atlas.evictCursor < pageEnd)
                ? static_cast<std::uint32_t>(atlas.evictCursor - (kTileAtlasPageClear + 1))
                : 0u;
        std::uint32_t bestScore = (!allowVisible && gAppState.frame > 0)
                                    ? gAppState.frame
                                    : std::numeric_limits<std::uint32_t>::max();
        std::uint32_t sampled = 0;
        for (std::uint32_t step = 0; step < usablePages && bestScore > 0 && sampled < kEvictSampleMax; ++step) {
            const std::uint32_t page = (kTileAtlasPageClear + 1) + ((startOffset + step) % usablePages);
            const std::uint64_t blocked = allowVisible ? atlas.pinned[page] : (atlas.visible[page] | atlas.pinned[page]);
            std::uint64_t runs = FreeRuns(blocked, level);
            while (runs != 0) {
                const auto origin = static_cast<std::uint8_t>(std::countr_zero(runs));
                runs &= runs - 1;
                const auto score =
                    TileAtlasRunScore(static_cast<TileAtlasPage>(page), origin, level, bestScore, allowVisible);
                if (score) {
                    bestPage = page;
                    bestOrigin = origin;
                    bestScore = *score;
                    if (bestScore == 0) {
                        break;
                    }
                }
                if (bestPage != kTileAtlasPageMax && ++sampled >= kEvictSampleMax) {
                    break;
                }
            }
        }
    };

    scanPass(false);
    const bool evictedVisible = bestPage == kTileAtlasPageMax && forAction;
    if (evictedVisible) {
        scanPass(true);
    }
    if (bestPage == kTileAtlasPageMax) {
        return kTileAtlasCellInvalid;
    }
    atlas.evictCursor = static_cast<TileAtlasPage>(
        (bestPage + 1 < pageEnd) ? (bestPage + 1) : (kTileAtlasPageClear + 1));
    const auto page = static_cast<TileAtlasPage>(bestPage);
    for (unsigned b = bestOrigin; b < unsigned{bestOrigin} + blocks;) {
        if (((atlas.used[page] >> b) & 1) == 0) {
            ++b;
            continue;
        }
        TileAtlasOwner& evictOwner = TileAtlasOwnerAt(atlas, page, static_cast<std::uint8_t>(b));
        TileState* tile = TileOwnerResolve(evictOwner);
        MIDORI_ASSERT(tile && TileEvictable(evictOwner.canvas, *tile, evictedVisible),
                      "atlas page {} block {} became unevictable", page, b);
        const Canvas evictedCanvas = evictOwner.canvas;
        const TileKey evictedKey = tile->key;
        b += TileAtlasLevelBlocks(evictOwner.level);
        TileEvict(*tile);
        if (TileKeyMip(evictedKey) != 0) {
            CanvasState& cs = gAppState.canvases[evictedCanvas];
            if (const auto mip0 = cs.tileIndices.find(TileKeyWithMip(evictedKey, 0)); mip0 != cs.tileIndices.end()) {
                cs.tiles[mip0->second].flags &= ~TileFlags::MipsLoaded;
            }
        }
    }
    return TileAtlasCellPlace(page, bestOrigin, level, owner);
}

[[nodiscard]] TileState* SelectionOwnerResolve(SelectionOwner& owner) noexcept {
    if (owner.canvas == kCanvasInvalid) {
        return nullptr;
    }
    CanvasState& canvas = gAppState.canvases[owner.canvas];
    if (owner.tileIndex < canvas.tiles.size() && canvas.tiles[owner.tileIndex].key == owner.key) {
        return &canvas.tiles[owner.tileIndex];
    }
    const auto found = canvas.tileIndices.find(owner.key);
    if (found == canvas.tileIndices.end()) {
        return nullptr;
    }
    owner.tileIndex = found->second;
    return &canvas.tiles[found->second];
}

[[nodiscard]] TileAtlasCell SelectionAtlasPlace(SelectionPage page, SelectionOwner owner) noexcept {
    SelectionAtlasState& sel = gAppState.selectionAtlas;
    const std::uint32_t chunk = page / kSelectionChunkBits;
    const std::uint64_t bit = std::uint64_t{1} << (page % kSelectionChunkBits);
    sel.used[chunk] |= bit;
    sel.pinned[chunk] |= bit;
    SelectionOwnerAt(sel, page) = owner;
    return SelectionCellMake(page);
}

[[nodiscard]] TileAtlasCell SelectionAtlasPlaceFree(SelectionOwner owner) noexcept {
    ZoneScopedN("SelectionAtlasPlaceFree");
    const SelectionAtlasState& sel = gAppState.selectionAtlas;
    const std::uint32_t chunkEnd = std::uint32_t{sel.count} * kSelectionAtlasChunks;
    for (std::uint32_t c = 0; c < chunkEnd; ++c) {
        // Chunk 0 bit 0 is kSelectionPageClear (reserved during GraphicsInit, marked used).
        const std::uint64_t avail = ~sel.used[c];
        if (avail != 0) {
            const auto bit = static_cast<std::uint32_t>(std::countr_zero(avail));
            return SelectionAtlasPlace(static_cast<SelectionPage>((c * kSelectionChunkBits) + bit), owner);
        }
    }
    return kTileAtlasCellInvalid;
}

[[nodiscard]] TileAtlasCell SelectionAtlasPlaceEvicting(SelectionOwner owner, bool forAction) noexcept {
    ZoneScopedN("SelectionAtlasPlaceEvicting");
    SelectionAtlasState& sel = gAppState.selectionAtlas;
    SelectionPage bestPage = kSelectionAtlasPageMax;
    const std::uint32_t chunkEnd = std::uint32_t{sel.count} * kSelectionAtlasChunks;

    const auto scanPass = [&](bool allowVisible) {
        std::uint32_t bestAge = (!allowVisible && gAppState.frame > 0)
                                  ? gAppState.frame
                                  : std::numeric_limits<std::uint32_t>::max();
        for (std::uint32_t c = 0; c < chunkEnd && bestAge > 0; ++c) {
            const std::uint64_t blocked = allowVisible ? sel.pinned[c] : (sel.visible[c] | sel.pinned[c]);
            std::uint64_t candidates = sel.used[c] & ~blocked;
            while (candidates != 0) {
                const auto bit = static_cast<std::uint32_t>(std::countr_zero(candidates));
                candidates &= candidates - 1;
                const auto page = static_cast<SelectionPage>((c * kSelectionChunkBits) + bit);
                SelectionOwner& cur = SelectionOwnerAt(sel, page);
                const TileState* tile = SelectionOwnerResolve(cur);
                if (!tile || tile->visibleFrame >= bestAge || !TileEvictable(cur.canvas, *tile, allowVisible)) {
                    continue;
                }
                bestPage = page;
                bestAge = tile->visibleFrame;
                if (bestAge == 0) {
                    break;
                }
            }
        }
    };

    scanPass(false);
    const bool evictedVisible = bestPage == kSelectionAtlasPageMax && forAction;
    if (evictedVisible) {
        scanPass(true);
    }
    if (bestPage == kSelectionAtlasPageMax) {
        return kTileAtlasCellInvalid;
    }
    TileState* tile = SelectionOwnerResolve(SelectionOwnerAt(sel, bestPage));
    MIDORI_ASSERT(tile && TileEvictable(SelectionOwnerAt(sel, bestPage).canvas, *tile, evictedVisible),
                  "selection page {} became unevictable", bestPage);
    TileEvict(*tile);
    return SelectionAtlasPlace(bestPage, owner);
}

} // namespace

// A level-0 tile queued to build its level 1-3 tiles, or to swap blocks with history, stays until the submit records
// it. A composite tile is composited again when needed.
bool TileEvictable(Canvas canvas, const TileState& tile, bool allowVisible) noexcept {
    if (!HasAnyFlag(tile.flags, TileFlags::Loaded)
        || (!allowVisible && tile.visibleFrame == gAppState.frame)
        || TileAtlasCellIsConstant(tile.cell)
        || !(TilePersisted(tile.flags) || HasAnyFlag(tile.flags, TileFlags::Composite))
        || tile.transfer != TileTransfer::None) {
        return false;
    }
    if (gAppState.stroke.canvas == canvas && StrokeHasTile(gAppState.stroke, canvas, tile.key)) {
        return false;
    }
    const CanvasState& canvasState = gAppState.canvases[canvas];
    if (!canvasState.compositeActivePositions.empty() && TileKeyMip(tile.key) == 0
        && std::ranges::contains(canvasState.compositeActivePositions, TileGridPosKey(tile.key))) {
        return false;
    }
    const std::vector<TileKey>& mipBuilds = canvasState.mipBuilds;
    if (!mipBuilds.empty() && std::ranges::find(mipBuilds, tile.key) != mipBuilds.end()) {
        return false;
    }
    const std::vector<HistoryOp>& ops = gAppState.historyPool.ops;
    return ops.empty() || !std::ranges::binary_search(ops, tile.cell, {}, &HistoryOp::cell);
}

void TileEvict(TileState& tile) noexcept {
    ZoneScopedN("TileEvict");
    TileAtlasCellFree(tile.cell);
    tile.cell = kTileAtlasCellInvalid;
    tile.flags &= ~(TileFlags::Loaded | TileFlags::Editable);
}

TileAtlasCell TileAtlasCellTake(std::uint8_t level, Canvas canvas, TileKey key, bool forAction) noexcept {
    ZoneScopedN("TileAtlasCellTake");
    MIDORI_ASSERT(level < kTileMipMax, "atlas level {}", level);
    const TileAtlasOwner owner{.key = key, .canvas = canvas, .level = level};
    TileAtlasState& atlas = gAppState.atlas;
    if (const TileAtlasCell cell = TileAtlasCellPlaceFree(level, owner); cell != kTileAtlasCellInvalid) {
        // When the newest atlas crosses 50% page occupancy, prefetch the next atlas asynchronously in VRAM.
        if (atlas.count > 0 && atlas.count < atlas.limit) {
            const std::uint32_t lastStart = static_cast<std::uint32_t>(atlas.count - 1) * kTileAtlasPages;
            std::uint32_t usedPages = 0;
            for (std::uint32_t p = lastStart; p < lastStart + kTileAtlasPages; ++p) {
                usedPages += atlas.used[p] != 0 ? 1u : 0u;
            }
            if (usedPages >= kTileAtlasPages / 2) {
                GraphicsTileAtlasPrefetch(atlas.count);
            }
        }
        return cell;
    }
    // A new atlas before any eviction: evicted tiles cost a transfer to show again.
    if (atlas.count < atlas.limit) {
        if (GraphicsTileAtlasCreate(atlas.count)) {
            ++atlas.count;
            return TileAtlasCellPlaceFree(level, owner);
        }
        // Background allocation is in flight: yield this frame instead of blocking or evicting.
        if (GraphicsTileAtlasPending()) {
            return kTileAtlasCellInvalid;
        }
    }
    return TileAtlasCellPlaceEvicting(level, owner, forAction);
}

TileAtlasCell SelectionAtlasCellTake(Canvas canvas, TileKey key, bool forAction) noexcept {
    ZoneScopedN("SelectionAtlasCellTake");
    const SelectionOwner owner{.key = key, .canvas = canvas};
    SelectionAtlasState& sel = gAppState.selectionAtlas;
    if (const TileAtlasCell cell = SelectionAtlasPlaceFree(owner); cell != kTileAtlasCellInvalid) {
        if (sel.count > 0 && sel.count < sel.limit) {
            const std::uint32_t lastChunkStart = static_cast<std::uint32_t>(sel.count - 1) * kSelectionAtlasChunks;
            std::uint32_t used = 0;
            for (std::uint32_t c = lastChunkStart; c < lastChunkStart + kSelectionAtlasChunks; ++c) {
                used += static_cast<std::uint32_t>(std::popcount(sel.used[c]));
            }
            if (used >= kSelectionAtlasPages / 2) {
                GraphicsSelectionAtlasPrefetch(sel.count);
            }
        }
        return cell;
    }
    if (sel.count < sel.limit) {
        if (GraphicsSelectionAtlasCreate(sel.count)) {
            ++sel.count;
            return SelectionAtlasPlaceFree(owner);
        }
        if (GraphicsSelectionAtlasPending()) {
            return kTileAtlasCellInvalid;
        }
    }
    return SelectionAtlasPlaceEvicting(owner, forAction);
}

void TileAtlasCellFree(TileAtlasCell cell) noexcept {
    ZoneScopedN("TileAtlasCellFree");
    if (TileAtlasCellIsConstant(cell)) {
        return;
    }
    if (TileAtlasCellIsSelection(cell)) {
        SelectionAtlasState& sel = gAppState.selectionAtlas;
        const SelectionPage page = SelectionCellPage(cell);
        const std::uint32_t chunk = page / kSelectionChunkBits;
        const std::uint64_t bit = std::uint64_t{1} << (page % kSelectionChunkBits);
        MIDORI_ASSERT((sel.used[chunk] & bit) != 0, "selection cell {:#x} not taken", cell);
        sel.used[chunk] &= ~bit;
        sel.visible[chunk] &= ~bit;
        sel.pinned[chunk] &= ~bit;
        SelectionOwnerAt(sel, page) = {};
        return;
    }
    TileAtlasState& atlas = gAppState.atlas;
    const TileAtlasPage page = TileAtlasCellPage(cell);
    const std::uint8_t block = TileAtlasCellBlock(cell);
    const std::uint8_t level = TileAtlasCellLevel(cell);
    const std::uint64_t mask = BlockMask(block, level);
    MIDORI_ASSERT((atlas.used[page] & mask) == mask, "atlas cell {:#x} not taken", cell);
    atlas.used[page] &= ~mask;
    atlas.visible[page] &= ~mask;
    atlas.pinned[page] &= ~mask;
    for (std::uint8_t b = block; b < block + TileAtlasLevelBlocks(level); ++b) {
        TileAtlasOwnerAt(atlas, page, b) = {};
    }
}

void TileAtlasCellOwn(TileAtlasCell cell, Canvas canvas, TileKey key) noexcept {
    ZoneScopedN("TileAtlasCellOwn");
    if (TileAtlasCellIsConstant(cell)) {
        return;
    }
    if (TileAtlasCellIsSelection(cell)) {
        SelectionAtlasState& sel = gAppState.selectionAtlas;
        const SelectionPage page = SelectionCellPage(cell);
        const std::uint32_t chunk = page / kSelectionChunkBits;
        const std::uint64_t bit = std::uint64_t{1} << (page % kSelectionChunkBits);
        if (canvas == kCanvasInvalid) {
            sel.pinned[chunk] |= bit;
        }
        SelectionOwnerAt(sel, page) = SelectionOwner{.key = key, .canvas = canvas};
        return;
    }
    const TileAtlasPage page = TileAtlasCellPage(cell);
    const std::uint8_t block = TileAtlasCellBlock(cell);
    const std::uint8_t level = TileAtlasCellLevel(cell);
    if (canvas == kCanvasInvalid) {
        gAppState.atlas.pinned[page] |= BlockMask(block, level);
    }
    for (std::uint8_t b = block; b < block + TileAtlasLevelBlocks(level); ++b) {
        TileAtlasOwnerAt(gAppState.atlas, page, b) = TileAtlasOwner{.key = key, .canvas = canvas, .level = level};
    }
}

void TileAtlasVisibleClear() noexcept {
    gAppState.atlas.visible.fill(0);
    gAppState.selectionAtlas.visible.fill(0);
}

void TileAtlasCellMarkVisible(TileAtlasCell cell) noexcept {
    if (cell == kTileAtlasCellInvalid || TileAtlasCellIsConstant(cell)) {
        return;
    }
    if (TileAtlasCellIsSelection(cell)) {
        const SelectionPage page = SelectionCellPage(cell);
        gAppState.selectionAtlas.visible[page / kSelectionChunkBits] |=
            std::uint64_t{1} << (page % kSelectionChunkBits);
        return;
    }
    gAppState.atlas.visible[TileAtlasCellPage(cell)] |=
        BlockMask(TileAtlasCellBlock(cell), TileAtlasCellLevel(cell));
}

void TileAtlasCellSyncPinned(const TileState& tile) noexcept {
    if (tile.cell == kTileAtlasCellInvalid || TileAtlasCellIsConstant(tile.cell)) {
        return;
    }
    const bool pin = !HasAnyFlag(tile.flags, TileFlags::Loaded)
                  || !(TilePersisted(tile.flags) || HasAnyFlag(tile.flags, TileFlags::Composite))
                  || tile.transfer != TileTransfer::None;
    if (TileAtlasCellIsSelection(tile.cell)) {
        const SelectionPage page = SelectionCellPage(tile.cell);
        const std::uint32_t chunk = page / kSelectionChunkBits;
        const std::uint64_t bit = std::uint64_t{1} << (page % kSelectionChunkBits);
        if (pin) {
            gAppState.selectionAtlas.pinned[chunk] |= bit;
        } else {
            gAppState.selectionAtlas.pinned[chunk] &= ~bit;
        }
        return;
    }
    const TileAtlasPage page = TileAtlasCellPage(tile.cell);
    const std::uint64_t mask = BlockMask(TileAtlasCellBlock(tile.cell), TileAtlasCellLevel(tile.cell));
    if (pin) {
        gAppState.atlas.pinned[page] |= mask;
    } else {
        gAppState.atlas.pinned[page] &= ~mask;
    }
}

Result<void> TileNew(Tile tile) noexcept {
    ZoneScopedN("TileNew");
    MIDORI_ASSERT(tile.canvas < kCanvasMax && gAppState.canvases[tile.canvas].id == tile.canvas, "invalid canvas {}",
                  tile.canvas);
    CanvasState& canvas = gAppState.canvases[tile.canvas];
    const TileKey key = TileKeyMake(tile.layer, tile.mip, tile.gridPos);
    if (canvas.tileIndices.contains(key)) {
        return {};
    }
    const bool isSelection = tile.layer == canvas.selection && tile.mip == 0;
    const TileAtlasCell cell = isSelection ? SelectionAtlasCellTake(tile.canvas, key, true)
                                           : TileAtlasCellTake(tile.mip, tile.canvas, key, true);
    if (cell == kTileAtlasCellInvalid) {
        MIDORI_LOG_WARN("TileNew: all {} {} pages hold visible or unsaved tiles",
                        isSelection ? std::uint32_t{gAppState.selectionAtlas.limit} * kSelectionAtlasPages
                                    : std::uint32_t{gAppState.atlas.limit} * kTileAtlasPages,
                        isSelection ? "selection" : "atlas");
        return std::unexpected(Error::TileAtlasFull);
    }
    TileInsert(canvas, key, cell);
    canvas.creates.push_back(key);
    canvas.modified = true;
    if (tile.mip == 0) {
        LayerCompositesTouch(canvas, key);
    }
    return {};
}

TileState& TileInsert(CanvasState& canvas, TileKey key, TileAtlasCell cell) noexcept {
    ZoneScopedN("TileInsert");
    canvas.tileIndices.emplace(key, static_cast<std::uint32_t>(canvas.tiles.size()));
    canvas.tiles.push_back(TileState{
        .key = key,
        .edits = 0,
        .cacheEdits = 0,
        .saveEdits = 0,
        .visibleFrame = gAppState.frame,
        .cell = cell,
        .flags = TileFlags::Modified,
        .transfer = TileTransfer::None,
    });
    ++canvas.layers[key >> kTileLayerBitOffset].tileCount;
    return canvas.tiles.back();
}

void TileMipsDelete(Canvas canvas, TileKey key) noexcept {
    ZoneScopedN("TileMipsDelete");
    CanvasState& canvasState = gAppState.canvases[canvas];
    if (const auto mip0 = canvasState.tileIndices.find(TileKeyWithMip(key, 0)); mip0 != canvasState.tileIndices.end()) {
        canvasState.tiles[mip0->second].flags &= ~TileFlags::MipsLoaded;
    }
    const auto layer = static_cast<Layer>(key >> kTileLayerBitOffset);
    for (TileMip mip = 1; mip < kTileMipMax; ++mip) {
        if (!TileDelete(Tile{.canvas = canvas, .mip = mip, .layer = layer, .gridPos = TileKeyGridPos(key)})) {
            MIDORI_LOG_WARN("TileMipsDelete: tile {:#018x} level {} not deleted", key, mip);
        }
    }
}

TileMip TileDrawnLevel(const CanvasState& canvas, TileKey key, TileMip viewLevel) noexcept {
    const auto loaded = [&](int mip) {
        if (mip < 0 || mip >= kTileMipMax) {
            return false;
        }
        const auto found = canvas.tileIndices.find(TileKeyWithMip(key, static_cast<TileMip>(mip)));
        return found != canvas.tileIndices.end() && HasAnyFlag(canvas.tiles[found->second].flags, TileFlags::Loaded);
    };
    for (int distance = 0; distance < kTileMipMax; ++distance) {
        if (loaded(viewLevel - distance)) {
            return static_cast<TileMip>(viewLevel - distance);
        }
        if (loaded(viewLevel + distance)) {
            return static_cast<TileMip>(viewLevel + distance);
        }
    }
    return kTileMipMax;
}

bool TileDrawn(const CanvasState& canvas, const TileState& tile, TileMip viewLevel) noexcept {
    if (!HasAnyFlag(tile.flags, TileFlags::Loaded)) {
        return false;
    }
    const TileMip mip = TileKeyMip(tile.key);
    if (mip == viewLevel) {
        return true;
    }
    return mip == TileDrawnLevel(canvas, tile.key, viewLevel);
}

Result<void> TileDelete(Tile tile) noexcept {
    ZoneScopedN("TileDelete");
    MIDORI_ASSERT(tile.canvas < kCanvasMax && gAppState.canvases[tile.canvas].id == tile.canvas, "invalid canvas {}",
                  tile.canvas);
    CanvasState& canvas = gAppState.canvases[tile.canvas];
    const TileKey key = TileKeyMake(tile.layer, tile.mip, tile.gridPos);
    if (!canvas.tileIndices.contains(key)) {
        return {};
    }
    if (tile.mip == 0) {
        TileMipsDelete(tile.canvas, key);
        std::erase(canvas.mipBuilds, key);
        LayerCompositesTouch(canvas, key);
    }
    const auto it = canvas.tileIndices.find(key);
    const std::uint32_t index = it->second;
    canvas.tileIndices.erase(it);
    // The GPU may still read the cell in a frame in flight; its next fill is recorded after that frame.
    if (canvas.tiles[index].cell != kTileAtlasCellInvalid) {
        TileAtlasCellFree(canvas.tiles[index].cell);
    }
    // Copies not recorded yet would touch the freed cell. Slots a job or the GPU holds are orphaned: they finish
    // and are dropped, even if a tile with the same key comes back meanwhile.
    for (auto* slots : {&gAppState.transfers.uploads, &gAppState.transfers.downloads}) {
        for (TileSlot& slot : *slots) {
            if (slot.state == TileSlotState::Free || slot.canvas != tile.canvas || slot.key != key) {
                continue;
            }
            if (slot.state == TileSlotState::Ready || slot.state == TileSlotState::Record) {
                slot.state = TileSlotState::Free;
            }
            slot.canvas = kCanvasInvalid;
        }
    }
    std::erase(canvas.creates, key);
    if (HasAnyFlag(canvas.tiles[index].flags, TileFlags::Saved)) {
        canvas.tileDeletes.push_back(key);
    }
    if (index != canvas.tiles.size() - 1) {
        canvas.tiles[index] = canvas.tiles.back();
        canvas.tileIndices[canvas.tiles[index].key] = index;
    }
    canvas.tiles.pop_back();
    --canvas.layers[tile.layer].tileCount;
    canvas.modified = true;
    return {};
}

} // namespace Midori
