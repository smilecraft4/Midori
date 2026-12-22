#pragma once

#include "midori/base.hpp"
#include "midori/color.hpp"
#include "midori/export_zone.hpp"
#include "midori/platform.hpp"
#include "midori/ruler.hpp"
#include "midori/tile_map.hpp"
#include "midori/viewport.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

struct MDBX_env;

namespace Midori {

struct Job;

using Layer = std::uint16_t;
constexpr Layer kLayerMax = 0b111111111111 + 1;
constexpr Layer kLayerInvalid = std::numeric_limits<Layer>::max();
constexpr std::size_t kLayerNameLenMax = 64;

using Canvas = std::uint8_t;
constexpr Canvas kCanvasMax = 16;
constexpr Canvas kCanvasInvalid = std::numeric_limits<Canvas>::max();

using CanvasView = std::uint8_t;
constexpr CanvasView kCanvasViewMax = 64;
constexpr CanvasView kCanvasViewInvalid = std::numeric_limits<CanvasView>::max();

enum struct LayerFlags : std::uint8_t {
    None = 0,
    Folder = 1 << 0,
    Locked = 1 << 1,
    Mask = 1 << 2,
    Internal = 1 << 3, // the root folder: always the top of the order, around every other layer
    Deleted = 1 << 4,  // out of the order, its tiles kept while history can bring it back
    Dirty = 1 << 5,    // changed since the last save
    Hidden = 1 << 6,
    Purged = 1 << 7,   // Deleted for good, its tiles gone: the save deletes its entry and tile range, then frees its id
};
template<>
inline constexpr bool kEnumFlags<LayerFlags> = true;

// Lands in front of layersOrder[height]: a folder at height f holds [f - descendants, f], so height f puts the layer
// inside it on top, f + 1 above it.
struct LayerCreateInfo {
    float opacity{1.0f};
    Layer id{kLayerInvalid}; // if `kLayerInvalid` get any available id
    Layer height{};
    std::array<char, kLayerNameLenMax> name{};
    BlendMode blendMode{};
    LayerFlags flags{};
};

// Indexed by layer id.
struct LayerState {
    float opacity{1.0f};
    std::uint32_t contentGeneration{}; // folders: bumped when anything inside changes how it looks
    std::uint32_t tileCount{};         // tiles in memory or in the file
    Layer descendants{};               // folders: the heights [height - descendants, height) are inside
    BlendMode blendMode{};
    LayerFlags flags{};
};

// One file record per layer id, written with a memcpy.
struct LayerFileEntry {
    std::array<char, kLayerNameLenMax> name;
    float opacity;
    std::uint32_t contentGeneration;
    std::uint32_t tileCount;
    Layer descendants;
    BlendMode blendMode;
    LayerFlags flags; // Dirty and Purged are never written; a Deleted one is purged when opened
};
static_assert(std::is_trivially_copyable_v<LayerFileEntry>);
static_assert(sizeof(LayerFileEntry) == kLayerNameLenMax + 16);

constexpr std::uint32_t kCanvasFileMagic = 0x4F44494D; // "MIDO"
// 3: a root folder tops the order. 2: tiles are QOI. Versions 1 (raw tiles) and 2 still read.
constexpr std::uint32_t kCanvasFileVersion = 3;

// Keys of the meta table. A file without the tag entries has no tags.
enum struct CanvasFileMeta : std::uint32_t {
    Header,      // CanvasFileHeader
    LayersOrder, // CanvasState::layersOrder, raw
    TagNames,    // CanvasState::tagNames, raw, an empty name for a tag that does not exist
    TagTiles,    // CanvasState::tagTiles, raw
    TagHues,     // CanvasState::tagHues, raw; a file without it has the default hues
    ExportZones, // serialized CanvasState::exportZones; a file without it has none
    Rulers,      // serialized CanvasState::rulers; a file without it has none
};

// Written with a memcpy.
struct CanvasFileHeader {
    std::uint32_t magic;
    std::uint32_t version;
    Layer largestLayer;
    PixelFormat pixelFormat;
    std::uint8_t reserved; // zero
};
static_assert(std::is_trivially_copyable_v<CanvasFileHeader>);
static_assert(sizeof(CanvasFileHeader) == 12);

// The open canvas file, kept open (and locked) while the canvas lives. Tables: meta keyed by CanvasFileMeta,
// layers keyed by layer id, tiles keyed by TileKey.
struct CanvasFile {
    MDBX_env* env{}; // null while the canvas has no file
    std::uint32_t metaDbi{};
    std::uint32_t layersDbi{};
    std::uint32_t tilesDbi{};
};

// Ordered layer, mip, y, x from the top bit down, so a layer's tiles are one key range.
using TileKey = std::uint64_t;
constexpr std::size_t kTileXBitSize = 25;
constexpr std::size_t kTileXBitOffset = 0;
constexpr std::size_t kTileYBitSize = 25;
constexpr std::size_t kTileYBitOffset = kTileXBitOffset + kTileXBitSize;
constexpr std::size_t kTileMipBitSize = 2;
constexpr std::size_t kTileMipBitOffset = kTileYBitOffset + kTileYBitSize;
constexpr std::size_t kTileLayerBitSize = 12;
constexpr std::size_t kTileLayerBitOffset = kTileMipBitOffset + kTileMipBitSize;
static_assert((kTileLayerBitOffset + kTileLayerBitSize) <= sizeof(TileKey) * 8);
constexpr TileKey kTileLayerMask = ((TileKey{1} << kTileLayerBitSize) - 1) << kTileLayerBitOffset;

// Flags only describe finished work; work in flight is in TileTransfer.
enum struct TileFlags : std::uint8_t {
    None = 0,
    Loaded = 1 << 0,     // in its atlas cell; GPU work recorded from now on may read it
    Editable = 1 << 1,   // Loaded at mip 0
    Dirty = 1 << 2,      // Composite: what it is composited from changed since
    Modified = 1 << 3,   // differs from the saved version
    MipsLoaded = 1 << 4, // mip 0 root tile: all mip 1..3 tiles are currently Loaded in VRAM
    CachedDisk = 1 << 5, // the current version is in the disk cache
    Saved = 1 << 6,      // some version is in the canvas file
    Composite = 1 << 7,  // a folder's: never saved, cached or loaded; evicted, it is Dirty and composited again
};
template<>
inline constexpr bool kEnumFlags<TileFlags> = true;

enum struct TileTransfer : std::uint8_t {
    None = 0,
    Load = 1 << 0,  // read, decompress and upload
    Cache = 1 << 1, // download, compress and write to the cache
    Save = 1 << 2,  // download, compress and write to the canvas file
};
template<>
inline constexpr bool kEnumFlags<TileTransfer> = true;

// User-configurable memory budgets for the 2-tier tile cache (VRAM -> QOI Disk cache), in MiB.
constexpr std::uint32_t kVramBudgetMinMb = 256;
constexpr std::uint32_t kVramBudgetMaxMb = 6144;
constexpr std::uint32_t kVramBudgetDefaultMb = 1024;
constexpr std::uint32_t kDiskCacheBudgetMinMb = 0;
constexpr std::uint32_t kDiskCacheBudgetMaxMb = 16384;
constexpr std::uint32_t kDiskCacheBudgetDefaultMb = 4096;

// The color tile pool every canvas shares: up to kTileAtlasMax atlases of kTileAtlasPages pages, created as needed up
// to `atlas.limit` (from the VRAM budget). A page is one 256^2 RGBA8 slice with 4 mips (~21.3 MiB/atlas). Mirrored in
// atlas.hlsli.
using TileAtlas = std::uint16_t;
constexpr TileAtlas kTileAtlasMax = 256;
using TileAtlasPage = std::uint16_t;
constexpr TileAtlasPage kTileAtlasPages = 64;
constexpr TileAtlasPage kTileAtlasPageMax = static_cast<TileAtlasPage>(kTileAtlasMax * kTileAtlasPages);
// Holds the transparent cell new tiles start from. Never handed out.
constexpr TileAtlasPage kTileAtlasPageClear = 0;

[[nodiscard]] constexpr TileAtlas TileAtlasPageAtlas(TileAtlasPage page) noexcept {
    return static_cast<TileAtlas>(page / kTileAtlasPages);
}

[[nodiscard]] constexpr TileAtlasPage TileAtlasPageSlice(TileAtlasPage page) noexcept {
    return page % kTileAtlasPages;
}

// A page is 64 blocks of 32^2 in Morton order. A level-k tile takes an aligned cell of 256 >> k, a run of
// 64 >> 2k blocks; the page's mips give its coarser levels, and box mips stay inside the cell.
constexpr std::uint8_t kTileAtlasBlocks = 64;

// Dedicated R8_UNORM mip-0-only selection pool: up to kSelectionAtlasMax atlases of 256 slices (16 MiB/atlas, 64 KiB/tile).
// Stored in 64-tile chunks (4 chunks per atlas) so linear bitset scans touch 64 tiles per word in L1. Mirrored in atlas.hlsli.
using SelectionAtlas = std::uint8_t;
constexpr SelectionAtlas kSelectionAtlasMax = 32;
using SelectionPage = std::uint16_t;
constexpr SelectionPage kSelectionAtlasPages = 256;
constexpr SelectionPage kSelectionAtlasPageMax = static_cast<SelectionPage>(kSelectionAtlasMax * kSelectionAtlasPages);
constexpr SelectionPage kSelectionPageClear = 0; // atlas 0 slice 0: always 0.0, never handed out
constexpr SelectionPage kSelectionPageSolid = 1; // atlas 0 slice 1: always 1.0, shared by all solid selection tiles
constexpr std::uint32_t kSelectionChunkBits = 64;
constexpr std::uint32_t kSelectionAtlasChunks = kSelectionAtlasPages / kSelectionChunkBits; // 4 chunks/atlas
constexpr std::uint32_t kSelectionChunkMax = std::uint32_t{kSelectionAtlasMax} * kSelectionAtlasChunks; // 128 chunks

[[nodiscard]] constexpr SelectionAtlas SelectionPageAtlas(SelectionPage page) noexcept {
    return static_cast<SelectionAtlas>(page / kSelectionAtlasPages);
}

[[nodiscard]] constexpr SelectionPage SelectionPageSlice(SelectionPage page) noexcept {
    return page % kSelectionAtlasPages;
}

// One allocation:
// - Color cell:     page << 8 | Morton index of its first block << 2 | level
// - Selection cell: kSelectionCellFlag | (selectionPage << 8)
using TileAtlasCell = std::uint32_t;
constexpr TileAtlasCell kTileAtlasCellInvalid = std::numeric_limits<TileAtlasCell>::max();
constexpr TileAtlasCell kSelectionCellFlag = TileAtlasCell{1} << 30;

[[nodiscard]] constexpr bool TileAtlasCellIsSelection(TileAtlasCell cell) noexcept {
    return cell != kTileAtlasCellInvalid && (cell & kSelectionCellFlag) != 0;
}

[[nodiscard]] constexpr TileAtlasCell SelectionCellMake(SelectionPage page) noexcept {
    return kSelectionCellFlag | (TileAtlasCell{page} << 8);
}

[[nodiscard]] constexpr SelectionPage SelectionCellPage(TileAtlasCell cell) noexcept {
    return static_cast<SelectionPage>((cell & ~kSelectionCellFlag) >> 8);
}

constexpr TileAtlasCell kSelectionCellClear = SelectionCellMake(kSelectionPageClear);
constexpr TileAtlasCell kSelectionCellSolid = SelectionCellMake(kSelectionPageSolid);

[[nodiscard]] constexpr TileAtlasCell TileAtlasCellMake(TileAtlasPage page, std::uint8_t block,
                                                        std::uint8_t level) noexcept {
    return (TileAtlasCell{page} << 8) | (TileAtlasCell{block} << 2) | level;
}

[[nodiscard]] constexpr TileAtlasPage TileAtlasCellPage(TileAtlasCell cell) noexcept {
    return static_cast<TileAtlasPage>(cell >> 8);
}

[[nodiscard]] constexpr std::uint8_t TileAtlasCellBlock(TileAtlasCell cell) noexcept {
    return static_cast<std::uint8_t>((cell >> 2) & 63);
}

[[nodiscard]] constexpr std::uint8_t TileAtlasCellLevel(TileAtlasCell cell) noexcept {
    return static_cast<std::uint8_t>(cell & 3);
}

[[nodiscard]] constexpr std::uint8_t TileAtlasLevelBlocks(std::uint8_t level) noexcept {
    return static_cast<std::uint8_t>(kTileAtlasBlocks >> (2 * level));
}

constexpr std::uint32_t kTileAtlasBlockSize = 32; // texels

// Texel origin of a cell in its page, from the Morton index of its first block. Mirrored in atlas.hlsli.
// Morton index of a 32^2 block to its column and row in a page or a level-0 tile, and back. x takes the even bits.
[[nodiscard]] constexpr std::uint32_t TileBlockX(std::uint32_t i) noexcept {
    return (i & 1) | ((i >> 1) & 2) | ((i >> 2) & 4);
}

[[nodiscard]] constexpr std::uint32_t TileBlockY(std::uint32_t i) noexcept {
    return ((i >> 1) & 1) | ((i >> 2) & 2) | ((i >> 3) & 4);
}

[[nodiscard]] constexpr std::uint8_t TileBlockIndex(std::uint32_t x, std::uint32_t y) noexcept {
    return static_cast<std::uint8_t>((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2)
                                     | ((y & 4) << 3));
}

[[nodiscard]] constexpr std::uint32_t TileAtlasCellX(TileAtlasCell cell) noexcept {
    return TileBlockX(TileAtlasCellBlock(cell)) * kTileAtlasBlockSize;
}

[[nodiscard]] constexpr std::uint32_t TileAtlasCellY(TileAtlasCell cell) noexcept {
    return TileBlockY(TileAtlasCellBlock(cell)) * kTileAtlasBlockSize;
}

constexpr TileAtlasCell kTileAtlasCellClear = TileAtlasCellMake(kTileAtlasPageClear, 0, 0);

// True for immutable shared constant cells (clear color, clear selection, solid selection) that are never freed,
// evicted, or written to.
[[nodiscard]] constexpr bool TileAtlasCellIsConstant(TileAtlasCell cell) noexcept {
    return cell == kTileAtlasCellClear || cell == kSelectionCellClear || cell == kSelectionCellSolid;
}

// Who holds a block. A tile is found through its canvas's tileIndices; kCanvasInvalid marks a block held by
// no tile (the clear cell, a stroke backup), which is never evicted.
struct TileAtlasOwner {
    TileKey key;
    std::uint32_t tileIndex{std::numeric_limits<std::uint32_t>::max()}; // cached index into canvas.tiles
    Canvas canvas{kCanvasInvalid};
    std::uint8_t level; // of the owner's whole cell, which may span more blocks than one lookup scans
};

// Per-atlas owner block, allocated on demand when an atlas is created (64 KiB each).
struct TileAtlasOwnersBlock {
    std::array<std::array<TileAtlasOwner, kTileAtlasBlocks>, kTileAtlasPages> pages;
};

// Owned by the main thread, in AppState. Only the pages of created atlases are in use.
struct TileAtlasState {
    std::array<std::uint64_t, kTileAtlasPageMax> used{};    // per page, bit i set: Morton block i is taken
    std::array<std::uint64_t, kTileAtlasPageMax> visible{}; // per page, bit i set: shown this frame (cleared each frame)
    std::array<std::uint64_t, kTileAtlasPageMax> pinned{};  // per page, bit i set: unowned, unloaded, unpersisted, or in transfer
    std::array<std::unique_ptr<TileAtlasOwnersBlock>, kTileAtlasMax> owners{};
    TileAtlas count{};       // atlases created by the graphics backend, [0, count)
    TileAtlas limit{16};     // runtime cap from VRAM budget, [2, kTileAtlasMax]
    TileAtlasPage evictCursor{kTileAtlasPageClear + 1}; // rotating clock hand for bounded-sample eviction
};

[[nodiscard]] inline TileAtlasOwner& TileAtlasOwnerAt(TileAtlasState& atlas, TileAtlasPage page,
                                                      std::uint8_t block) noexcept {
    const TileAtlas a = TileAtlasPageAtlas(page);
    if (!atlas.owners[a]) {
        atlas.owners[a] = std::make_unique<TileAtlasOwnersBlock>();
    }
    return atlas.owners[a]->pages[TileAtlasPageSlice(page)][block];
}

// Who holds a selection tile page; kCanvasInvalid marks an unowned page (clear page or stroke backup).
struct SelectionOwner {
    TileKey key{};
    std::uint32_t tileIndex{std::numeric_limits<std::uint32_t>::max()};
    Canvas canvas{kCanvasInvalid};
};

// Per-selection-atlas owner block (256 entries, 4 KiB), kept cold outside the L1 chunk bitsets.
struct SelectionOwnersBlock {
    std::array<SelectionOwner, kSelectionAtlasPages> pages;
};

// Chunked R8 selection pool state: 64 tiles per chunk, 4 chunks per 256-slice atlas.
struct SelectionAtlasState {
    std::array<std::uint64_t, kSelectionChunkMax> used{};    // bit i: tile (chunk * 64 + i) is taken
    std::array<std::uint64_t, kSelectionChunkMax> visible{}; // bit i: tile shown this frame
    std::array<std::uint64_t, kSelectionChunkMax> pinned{};  // bit i: unowned, unloaded, or in transfer
    std::array<std::unique_ptr<SelectionOwnersBlock>, kSelectionAtlasMax> owners{};
    SelectionAtlas count{};  // selection atlases created, [0, count)
    SelectionAtlas limit{4}; // runtime cap from VRAM budget, [1, kSelectionAtlasMax]
};

[[nodiscard]] inline SelectionOwner& SelectionOwnerAt(SelectionAtlasState& sel, SelectionPage page) noexcept {
    const SelectionAtlas a = SelectionPageAtlas(page);
    if (!sel.owners[a]) {
        sel.owners[a] = std::make_unique<SelectionOwnersBlock>();
    }
    return sel.owners[a]->pages[SelectionPageSlice(page)];
}

// A tile not visible in the current frame may lose its atlas cell; the lowest `visibleFrame` loses it first.
struct TileState {
    TileKey key;
    std::uint32_t edits;        // bumped by every edit; a finished download only counts if it saw the latest
    std::uint32_t cacheEdits;   // `edits` when the cache in flight was requested
    std::uint32_t saveEdits;    // `edits` when the save in flight was requested
    std::uint32_t visibleFrame; // last frame any window showed its grid position
    TileAtlasCell cell;         // valid while Loaded or waiting in `creates`; evicted tiles have none
    TileFlags flags;
    TileTransfer transfer;
};

// A grid position some view shows this frame where a layer has a tile.
struct CompositeWant {
    TileKey gridPos;    // level-0 key, layer bits zero
    std::uint8_t level; // the finest level a view shows it at
};

struct TileRead {
    TileKey key;
    TileFlags source; // CachedDisk or Saved
};

struct TileDownload {
    TileKey key;
    TileTransfer purpose; // Cache or Save
};

// The other version of one 32^2 block of a level-0 tile, in a slot of the history store (HistoryPoolState): from
// before the edit while it can be undone, from after it once undone.
struct HistoryBlock {
    TileKey key;
    std::uint32_t slot;
    std::uint8_t block; // Morton index in the tile
};

// A level-0 tile the edit created. While the edit is undone the tile is gone and `cell` keeps it, held by no tile so
// it is never evicted; kTileAtlasCellInvalid otherwise.
struct HistoryTile {
    TileKey key;
    TileAtlasCell cell;
};

// A layer a layer op changed, as it was before and after.
struct HistoryLayer {
    LayerState before;
    LayerState after;
    std::array<char, kLayerNameLenMax> beforeName;
    std::array<char, kLayerNameLenMax> afterName;
    Layer id;
};

// Around everything selected, in canvas units; empty when min >= max: nothing is, and nothing clips edits.
struct SelectionBounds {
    double minX{};
    double minY{};
    double maxX{};
    double maxY{};
};

[[nodiscard]] constexpr bool SelectionEmpty(const SelectionBounds& bounds) noexcept {
    return bounds.minX >= bounds.maxX || bounds.minY >= bounds.maxY;
}

// One edit: HistoryState::blocks[firstBlock, firstBlock + blockCount) and tiles[firstTile, firstTile + tileCount) for a
// stroke; layers[firstLayer, firstLayer + layerCount) and the layersOrder before then after it, from
// orders[firstOrder], for a layer op.
struct HistoryRecord {
    SelectionBounds selectionBefore; // `selection`: a stroke of the selection's mask, or a transform
    SelectionBounds selectionAfter;
    std::uint64_t sequence;          // orders records across canvases, the oldest goes first when the store is full
    std::uint32_t firstBlock;
    std::uint32_t blockCount;
    std::uint32_t firstTile;
    std::uint32_t tileCount;
    std::uint32_t firstLayer;
    std::uint32_t layerCount;
    std::uint32_t firstOrder;
    std::uint32_t orderBeforeCount;
    std::uint32_t orderAfterCount;
    std::uint32_t diskBytes; // 0: blocks live in VRAM; >0: QOI-compressed blob size in historyPool.diskCache
    bool selection;
};

// records[0, current) can be undone, the rest redone. Undo and redo swap each block with its tile's on the GPU, and
// delete or insert the created tiles; a layer op puts its layers and order back as they were before, or after. A
// Deleted layer no record names any more is purged.
struct HistoryState {
    std::vector<HistoryBlock> blocks;
    std::vector<HistoryTile> tiles;
    std::vector<HistoryLayer> layers;
    std::vector<Layer> orders;
    std::vector<HistoryRecord> records;
    std::uint32_t current{};
    // `current` as of the last save (or open/new); -1 when the saved state is no longer reachable via undo/redo.
    std::int32_t savedCurrent{};
    std::uint32_t pendingFrame{}; // gAppState.frame when `pending` last left 0 or a step was applied
    std::int32_t pending{};       // steps asked for and not applied yet: negative undoes, positive redoes
};

constexpr std::uint32_t kTagMax = 64;
constexpr std::size_t kTagNameLenMax = 32;

// The tags covering one tile's grid position, bit i for tag i. Tags only name places to organize and find them by,
// so a whole tile is the finest a tag covers.
struct TagTile {
    TileKey gridPos;    // TileGridPosKey: layer and mip bits zero
    std::uint64_t tags; // never 0: a grid position no tag covers has no entry
};
static_assert(std::is_trivially_copyable_v<TagTile>);

// The tiles of one tag that touch, diagonals included, by their grid positions' box.
struct TagIsland {
    std::int32_t minX;
    std::int32_t minY;
    std::int32_t maxX; // inclusive
    std::int32_t maxY;
    std::uint32_t tag;
};

// A merge in progress: no edit of its canvas until it is done. Each grid position's result tile is composited once the
// sources' tiles there are loaded; then the result takes the place of the sources, which are Deleted.
struct LayerMergeState {
    std::vector<TileKey> remaining; // level-0 keys of the grid positions left, layer bits zero
    std::vector<TileKey> queued;    // grid positions whose result tile the next submit composites
    Layer result{kLayerInvalid};    // kLayerInvalid: no merge
    Layer upper{kLayerInvalid};     // merged down into `lower`, or the folder flattened
    Layer lower{kLayerInvalid};     // kLayerInvalid when flattening a folder
};

// Owned and touched by the main thread only: jobs and the graphics backend drain the tile request queues
// and report back through the Tile*Done calls on the main thread. Lives in AppState::canvases, indexed by
// its id.
constexpr std::size_t kRulerHistoryMax = 64;

struct RulerHistoryState {
    std::vector<std::vector<Ruler>> undo;
    std::vector<std::vector<Ruler>> redo;
};

struct CanvasState {
    std::filesystem::path path; // empty until first saved
    std::vector<TileState> tiles;
    TileIndexMap tileIndices;
    std::vector<TileKey> creates;              // new tiles waiting for their atlas cell to be filled
    std::vector<TileKey> mipBuilds;            // level-0 tiles whose new level 1-3 tiles the next submit builds
    std::vector<TileKey> tileDeletes;          // tiles in the file deleted since the last save
    std::vector<TileKey> uploads;              // RAM cached tiles waiting for an upload slot
    std::vector<TileRead> reads;               // tiles waiting for a read + decompress + upload job
    std::vector<TileDownload> downloads;       // tiles waiting for a download slot
    std::vector<TileKey> cacheSaves;           // evicted tiles saved from their cache entry
    std::vector<CompositeWant> compositeWants; // sorted by grid position, rebuilt every frame by TilesMarkVisible
    std::vector<TileKey> compositeLoadWants;   // evicted child tiles needed by dirty composites (Action priority)
    std::vector<TileKey> compositeActivePositions; // gridPos keys of queued + pending composites protected from eviction
    std::vector<TileKey> composites;   // level-0 folder tiles the next submit composites, children before parents
    std::vector<Layer> layersOrder;    // layersOrder[height] = id, bottom to top, the root last; saved as one entry
    std::vector<Layer> freeLayers;     // largest first, so pop_back gives the smallest
    std::vector<Layer> selectedLayers; // picked together, any order; may hold layers gone since, see LayersSelected
    std::array<LayerState, kLayerMax> layers;
    std::array<std::array<char, kLayerNameLenMax>, kLayerMax> layerNames;
    // Derived from layersOrder, rebuilt after every change of it; kLayerInvalid for a layer out of the order, and for
    // the root's parent.
    std::array<Layer, kLayerMax> layerHeights;
    std::array<Layer, kLayerMax> layerParents;
    std::vector<TagTile> tagTiles;     // sorted by grid position
    std::vector<TagIsland> tagIslands; // by tag, each tag's in the order of their first tile; rebuilt with tagTiles
    // The places of the tiles carrying every selected tag, tag kTagMax; rebuilt with tagTiles and tagsSelected
    std::vector<TagIsland> tagSelectedIslands;
    std::array<std::array<char, kTagNameLenMax>, kTagMax> tagNames;
    std::array<float, kTagMax> tagHues{}; // 0 to 1, shown at a fixed saturation and value
    std::vector<ExportZone> exportZones;
    std::uint32_t nextExportZoneId{1};
    std::vector<Ruler> rulers;
    RulerHistoryState rulerHistory;
    std::uint32_t nextRulerId{1};
    bool rulerSnap{true};       // when true, painting strokes snap to enabled guide rulers
    bool symmetryEnabled{true}; // when true, active symmetry axes mirror/rotate strokes
    PerspectivePlane selectionPlane{PerspectivePlane::None}; // active plane for perspective box selection
    LayerMergeState merge;
    SelectionBounds selectionBounds;
    Color::Srgb backgroundColor{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f}; // under every layer, not saved yet
    CanvasFile file;
    CanvasFile cache; // a temporary file holding evicted tiles, only its tiles table used; null when not created
    // Its last autosave in the recovery folder, empty when none; removed once saved, and with the canvas.
    std::filesystem::path backup;
    // When recovered after a crash, the autosave its `file` is, removed with it; saving then asks where, as for a new
    // canvas, `path` only suggesting the file it was. Empty otherwise.
    std::filesystem::path recovered;
    HistoryState history;
    std::uint64_t tags{};             // bit i: tag i exists. Tags stay out of history
    std::uint64_t tagsChecked{};      // the tags the Tag tool edits and shows
    std::uint64_t tagsSelected{};     // tag.next and tag.previous go through the places carrying all of them
    Layer largestLayer{};
    Layer activeLayer{kLayerInvalid}; // strokes paint into it; kLayerInvalid when none
    // A Mask layer out of the order: coverage in its alpha clips every other stroke while `selectionBounds` is not
    // empty. Made with the first selection, never saved; kLayerInvalid before.
    Layer selection{kLayerInvalid};
    Canvas id{kCanvasInvalid}; // kCanvasInvalid marks the slot free
    PixelFormat pixelFormat{};
    bool modified{};           // changed since the last save, or since created
};

// A file shown in a window at exit, and how it was being worked on. Files of one window share `window`, a number
// counted from 0 in closing order, and reopen as its tabs.
struct OpenFile {
    std::filesystem::path path;
    Viewport viewport; // its tab's
    std::uint64_t tagsChecked;
    std::uint8_t window;
};

// These never ask the user anything; the App* calls wrap them with dialogs.
[[nodiscard]] Result<Canvas> CanvasNew() noexcept;
// Tiles stay in the file until visible.
[[nodiscard]] Result<Canvas> CanvasOpen(const std::filesystem::path& path) noexcept;
// Writes what changed since the last save into the canvas's file, in one transaction. The canvas must have one.
// Transparent level-0 tiles are deleted, from the file and the canvas, with their level 1-3 tiles. Both saves return
// Error::CanvasBusy while the canvas merges layers.
[[nodiscard]] Result<void> CanvasSave(Canvas canvas) noexcept;
// Writes the whole canvas into a new file that then replaces `path`, and keeps it as the canvas's file.
[[nodiscard]] Result<Canvas> CanvasSaveAs(Canvas canvas, const std::filesystem::path& path) noexcept;
// Writes the whole canvas into `path`, aside then renamed over it, without making it the canvas's file: an autosave.
// Error::CanvasBusy while the canvas merges layers.
[[nodiscard]] Result<void> CanvasBackup(Canvas canvas, const std::filesystem::path& path) noexcept;
// An autosave and the note beside it naming the file it was made from; nothing for an empty path.
void CanvasBackupRemove(const std::filesystem::path& backup) noexcept;
// Beside an autosave, the UTF-8 path of the file it was made from, empty for a canvas never saved.
[[nodiscard]] std::filesystem::path CanvasBackupNote(const std::filesystem::path& backup) noexcept;
// The file's size on disk and what its pages hold, in bytes; zero without a file.
struct CanvasFileSize {
    std::uint64_t file;
    std::uint64_t used;
};

[[nodiscard]] CanvasFileSize CanvasFileSizeGet(const CanvasFile& file) noexcept;

// The tiles `keys`, a TileBytes stride each: downloaded from the atlas, else read from the cache or the file;
// transparent where the canvas has none, or one is still being pasted. Waits for the GPU and the reads.
[[nodiscard]] Result<void> CanvasTilesGet(const CanvasState& canvas, std::span<const TileKey> keys,
                                          std::span<std::byte> pixels) noexcept;

// Unsaved changes are lost. Waits for every job.
void CanvasDestroy(Canvas canvas) noexcept;
// The tile caches a crash left in the temp directory; those another running Midori has open stay. Before any canvas.
void CacheLeftoversRemove() noexcept;
// Once per update, after the tiles shown this frame have `visibleFrame` set; never waits. Takes the finished jobs
// and GPU copies, queues the root composites the views need (wanting the layer tiles they read), then sends the
// loaded tiles no longer visible whose content is stored nowhere to their canvas's
// cache (which makes them evictable), and reads the visible tiles that are not loaded, from the cache or else the
// file. Above the occupancy watermark it evicts the tiles shown the longest ago. Transfers are bounded by the free
// slots; visible tiles past what the atlas holds stay unloaded. True when an update's budget ran out, leaving work.
[[nodiscard]] bool CanvasTilesStream() noexcept;
// Debug/perf helpers (call outside Submit): evicts all safe-to-evict tiles from VRAM (including visible ones), or
// resets the on-disk tile cache for canvases with no evicted-only modified tiles.
void CanvasTilePoolClear() noexcept;
void CanvasCacheClear() noexcept;
// The JobExecuteFn of tile reads and writes, on a job thread. A transparent level-0 tile is not written but flagged
// `empty`, and the main thread deletes it.
[[nodiscard]] Result<void> CanvasJobExecute(Job& job) noexcept;

// How views rebuild the canvas between its texels, sharpest last. The wider ones stay sharp where bilinear blurs:
// rotated, or between zoom steps. Mirrors kFilter* in tile.ps.hlsl.
enum struct CanvasFilter : std::uint8_t {
    Nearest,  // 1 tap: hard texels
    Bilinear, // 2x2: soft
    Bicubic,  // 4x4 Catmull-Rom: sharp, a slight halo at hard edges
    Mitchell, // 4x4 Mitchell-Netravali: smooth, almost no halo
    Lanczos2, // 4x4: sharp
    Lanczos3, // 6x6: sharpest, a little ringing at hard edges
    Count_,
};

struct CanvasViewCreateInfo {
    Viewport viewport{};
    int x{-1};      // `-1` for automatic x position
    int y{-1};      // `-1` for automatic y position
    int width{-1};  // `-1` for automatic width
    int height{-1}; // `-1` for automatic height
    Canvas canvas{kCanvasInvalid};
    Window window{kWindowInvalid};
};

// Client-area physical pixels of the view's window.
struct CanvasViewRect {
    int x;
    int y;
    int width; // 0: not shown
    int height;
};

// Lives in AppState::canvasViews, indexed by its id. Attached to `canvas` and owned by `window`, as one tab of one of
// its panes: it is destroyed with the window. Several views may show one canvas, each from its own viewport.
struct CanvasViewState {
    // Navigation history, apart from the canvas's: earlier viewports, the most recent last, and the ones stepped back
    // from. Each pan, zoom or rotation that ended somewhere else, reset or panel edit is one step.
    std::vector<Viewport> viewportUndo;
    std::vector<Viewport> viewportRedo;
    Viewport viewport;
    CanvasViewRect rect; // where it shows, from its window's layout at the start of each frame; empty as a hidden tab
    CanvasView id{kCanvasViewInvalid}; // kCanvasViewInvalid marks the slot free
    Canvas canvas{kCanvasInvalid};
    Window window{kWindowInvalid};
    std::uint8_t pane{}; // the leaf of its window's WindowLayout holding it
    std::uint8_t tab{};  // its place among the pane's tabs, from 0, left to right
};

[[nodiscard]] Result<CanvasView> CanvasViewCreate(CanvasViewCreateInfo createInfo) noexcept;
[[nodiscard]] Result<void> CanvasViewDestroy(CanvasView canvasView) noexcept;
struct CanvasCacheStats {
    std::uint64_t qoiBytes;  // live QOI-compressed tile bytes in temporary mmap cache
    std::uint64_t diskBytes; // total temp cache file size on disk
};

// Live compressed and on-disk byte counts across all open canvases' temporary tile caches.
[[nodiscard]] CanvasCacheStats CanvasCacheStatsGet() noexcept;

} // namespace Midori
