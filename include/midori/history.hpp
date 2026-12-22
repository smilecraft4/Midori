#pragma once

#include "midori/canvas.hpp"
#include <atomic>
#include <cstdint>
#include <limits>
#include <span>
#include <thread>
#include <vector>

namespace Midori {

struct StrokeState;

// Slots of the history store, a GPU buffer of 32^2 RGBA8 blocks without mips that every canvas shares.
constexpr std::uint32_t kHistoryBlockBytes = kTileAtlasBlockSize * kTileAtlasBlockSize * 4;
constexpr std::uint32_t kHistorySlotsPerMb = (1024u * 1024u) / kHistoryBlockBytes; // 256 slots per MiB
constexpr std::uint32_t kHistoryVramBudgetMinMb = 32;
constexpr std::uint32_t kHistoryVramBudgetMaxMb = 1024;
constexpr std::uint32_t kHistoryVramBudgetDefaultMb = 64;
constexpr std::uint32_t kHistoryDiskBudgetMinMb = 0;
constexpr std::uint32_t kHistoryDiskBudgetMaxMb = 8192;
constexpr std::uint32_t kHistoryDiskBudgetDefaultMb = 512;
constexpr std::uint32_t kHistorySlotInvalid = std::numeric_limits<std::uint32_t>::max();

// One block copy between a level-0 cell and a slot.
struct HistoryOp {
    std::uint32_t slot;
    TileAtlasCell cell;
    std::uint8_t block; // Morton index in the cell
    bool swap;          // false: the cell's block goes into the slot; true: they trade places
};

enum struct HistorySpillStage : std::uint8_t {
    Idle,     // no async spill in flight
    Queued,   // slots queued for Pass 1 RecordHistorySpill()
    Copying,  // GPU CopyBufferRegion submitted; waiting for fence
    Encoding, // worker job encoding QOI into `blob`
};

struct HistorySpillState {
    std::vector<std::uint32_t> slots;
    std::vector<std::byte> rawPixels;
    std::vector<std::byte> blob;
    std::thread encodeThread;
    std::uint64_t sequence{};
    std::uint64_t fence{};
    Canvas canvas{kCanvasInvalid};
    HistorySpillStage stage{HistorySpillStage::Idle};
    std::atomic<bool> encodeDone{false};
    bool encodeOk{false};
};

// Owned by the main thread, in AppState. The next submit records `ops` before anything else, so a cell freed after
// queuing its copy can be taken again: whatever fills it is recorded later. Pushes and steps wait for `ops` to be
// recorded, so no slot is in two ops of one dispatch.
struct HistoryPoolState {
    std::vector<std::uint32_t> freeSlots;
    std::vector<HistoryOp> ops; // at most `slotCapacity`, sorted by cell for TileEvictable
    HistorySpillState spill;    // proactive background VRAM -> QOI disk spill
    CanvasFile diskCache;       // temp mmap libmdbx DB holding QOI-compressed spilled history records
    std::uint64_t diskQoiBytes{}; // live compressed QOI bytes stored in `diskCache`
    std::uint64_t sequence{};   // records pushed so far
    std::uint32_t slotCapacity{}; // active GPU historyStore capacity in 4 KiB slots
};

// Initializes/applies `gAppState.historyVramBudgetMb` and `historyDiskBudgetMb` (resizing the GPU store and spilling
// or dropping oldest records when shrinking).
void HistoryBudgetApply() noexcept;
// Frees all history records belonging to `canvas` (returning VRAM slots and deleting spilled disk entries).
void HistoryCanvasClear(CanvasState& canvas) noexcept;
// Closes and deletes the temporary history disk cache file on shutdown.
void HistoryPoolShutdown() noexcept;

// Archives the blocks the stroke touched in the tiles it backed up, and notes the tiles it created, as one record of
// its canvas after dropping what could be redone. The oldest records of any canvas go while the store has too few
// free slots. The stroke must have no op waiting.
void HistoryPushStroke(StrokeState& stroke) noexcept;
// A layer op done on `canvas`, as one record after dropping what could be redone. `orderBefore` is the order before
// it, empty when the op kept the order; `layers` holds every layer it changed, with `before` set and `after` taken now.
void HistoryPushLayers(Canvas canvas, std::span<const Layer> orderBefore, std::span<HistoryLayer> layers) noexcept;
// Once per update, after the frame's visible tiles are marked: applies the canvas's next pending step once no stroke
// or merge is on it, no op is waiting and the step's tiles are loaded, keeping them wanted meanwhile. Steps waiting
// too long are dropped. A layer step applies at once.
void HistoryUpdate(Canvas canvas) noexcept;

} // namespace Midori
