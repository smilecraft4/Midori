#pragma once

#include "midori/base.hpp"
#include "midori/canvas.hpp"
#include "midori/platform.hpp"
#include "midori/tile.hpp"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

struct ImGuiContext;

namespace Midori {

// Graphics calls belong to the thread that called GraphicsInit, the same one as platform calls.

// Defined by the backend (win32_graphics.hpp).
struct GraphicsInitInfo;

[[nodiscard]] Result<void> GraphicsInit(GraphicsInitInfo initInfo) noexcept;
// Presents every window that needs a frame and can take one without blocking.
[[nodiscard]] Result<void> GraphicsUpdate() noexcept;
// Waits for the GPU to go idle, then releases everything.
void GraphicsTerminate() noexcept;

struct GraphicsWindowInitInfo {
    ImGuiContext* ui; // the window's UI context; its renderer backend lives until GraphicsWindowTerminate
    Window window;
};

[[nodiscard]] Result<void> GraphicsWindowInit(GraphicsWindowInitInfo initInfo) noexcept;
// Presents the window now, waiting until it can take a frame.
[[nodiscard]] Result<void> GraphicsWindowPresent(Window window) noexcept;
[[nodiscard]] Result<void> GraphicsWindowTerminate(Window window) noexcept;
// The window gets a frame at its next vblank, from GraphicsUpdate.
void GraphicsWindowRequestFrame(Window window) noexcept;

// The adapter's memory, in bytes: local is the GPU's own (all of it on an integrated GPU), non-local the system memory
// it reaches. The budget is what the system lets this process use. Zero when unknown.
struct GraphicsMemory {
    std::uint64_t localUsage;
    std::uint64_t localBudget;
    std::uint64_t nonLocalUsage;
    std::uint64_t nonLocalBudget;
};

[[nodiscard]] GraphicsMemory GraphicsMemoryGet() noexcept;

enum struct GraphicsBrushStatus : std::uint8_t {
    None,  // nothing compiling, nothing to report
    Compiling,
    Ready, // compiled, painting once GraphicsBrushUse
    Failed,
};

// A brush is a ToolShader index, below kToolShadersMax. Its stroke pipeline, from its MdslBrush::hlsl, compiles away
// from the main thread, one brush at a time in the order asked. Asked again while it waits or runs, the new HLSL takes
// the place of the old, whose result is dropped.
void GraphicsBrushCompile(std::uint32_t brush, std::string hlsl) noexcept;
// Ready or Failed once per compile that is not dropped, with its brush; Failed sets `log` to the compiler's errors.
GraphicsBrushStatus GraphicsBrushPoll(std::uint32_t& brush, std::string& log) noexcept;
// The brush's last Ready pipeline paints what the next submits record. Never during a stroke of it: its dabs hold the
// old brush's params.
void GraphicsBrushUse(std::uint32_t brush) noexcept;
// The brush's pipeline is in use. Until it is, its strokes would only paint the selection.
bool GraphicsBrushLoaded(std::uint32_t brush) noexcept;
// The image the brush's texture `slot` reads, below kMdslTexturesMax, its alpha straight; null for none. Outside any
// submit, and waits for the GPU.
[[nodiscard]] Result<void> GraphicsBrushTextureSet(std::uint32_t brush, std::uint32_t slot,
                                                   const PlatformImage* image) noexcept;

// GraphicsInit creates atlas 0; the others are created in order, outside any submit. Its pages start undefined.
// Non-blocking: starts background allocation when not ready yet and returns Error::TileAtlasFull until done.
[[nodiscard]] Result<void> GraphicsTileAtlasCreate(TileAtlas atlas) noexcept;
// Begins allocating `atlas`'s VRAM resource asynchronously on a background thread so GraphicsTileAtlasCreate does not
// stall the main thread when the current atlas fills up.
void GraphicsTileAtlasPrefetch(TileAtlas atlas) noexcept;
// True while a background tile atlas allocation is in flight or finished and waiting to be claimed.
[[nodiscard]] bool GraphicsTileAtlasPending() noexcept;

// Dedicated R8 selection atlases (256 slices, 1 mip, 16 MiB each). GraphicsInit creates atlas 0.
[[nodiscard]] Result<void> GraphicsSelectionAtlasCreate(SelectionAtlas atlas) noexcept;
void GraphicsSelectionAtlasPrefetch(SelectionAtlas atlas) noexcept;
[[nodiscard]] bool GraphicsSelectionAtlasPending() noexcept;

constexpr TileAtlasPage kTileAtlasDebugColumns = 8;
constexpr TileAtlasPage kTileAtlasDebugRows = (kTileAtlasPages + kTileAtlasDebugColumns - 1) / kTileAtlasDebugColumns;
// A UI texture (ImTextureID) of one created atlas's pages at mip 0, kTileAtlasDebugColumns pages per row,
// refreshed in each frame whose UI called this. Created on the first call; 0 when that failed.
[[nodiscard]] std::uint64_t GraphicsTileAtlasDebugTexture(TileAtlas atlas) noexcept;

constexpr SelectionPage kSelectionAtlasDebugColumns = 16;
constexpr SelectionPage kSelectionAtlasDebugRows =
    (kSelectionAtlasPages + kSelectionAtlasDebugColumns - 1) / kSelectionAtlasDebugColumns;
// A UI texture (ImTextureID) of one created R8 selection atlas's 256 slices (16x16 grayscale grid).
[[nodiscard]] std::uint64_t GraphicsSelectionAtlasDebugTexture(SelectionAtlas atlas) noexcept;

// Allocates the persistently mapped upload and readback transfer buffers for `slots` concurrent tiles (called once at
// startup after preferences load).
[[nodiscard]] Result<void> GraphicsTileTransfersInit(TileTransferSlot slots) noexcept;
// A transfer slot's mapped memory, kTileSlotBytes, valid from GraphicsTileTransfersInit to GraphicsTerminate. Each submit records
// the copies of the slots in TileSlotState::Record (gAppState.transfers) and moves them to Gpu with the fence it
// signals; a job may use the memory from another thread while its slot is in TileSlotState::Job.
[[nodiscard]] std::byte* GraphicsTileUploadMemory(TileTransferSlot slot) noexcept;
[[nodiscard]] std::byte* GraphicsTileDownloadMemory(TileTransferSlot slot) noexcept;
// The GPU is done with everything recorded before a fence value up to this one.
[[nodiscard]] std::uint64_t GraphicsCompletedFence() noexcept;
// The async COPY queue is done with tile uploads up to this fence value (falls back to DIRECT fence if no COPY queue).
[[nodiscard]] std::uint64_t GraphicsCopyCompletedFence() noexcept;

// Waits for the GPU. A TileBytes stride per cell, each tile TileLevelBytes of its level, both in the atlas's RGBA8.
// First records pending new tiles, uploads, the stroke and level builds so far.
[[nodiscard]] Result<void> GraphicsTilesDownload(std::span<const TileAtlasCell> cells,
                                                 std::span<std::byte> pixels) noexcept;
// Resizes the GPU history store and ops buffers to `slotCapacity` 4 KiB slots (waits for GPU, copies live prefix).
[[nodiscard]] bool GraphicsHistoryResize(std::uint32_t slotCapacity) noexcept;
// Waits for GPU (flushing pending history ops first), then downloads `slots` (4 KiB each) into `pixels`.
[[nodiscard]] bool GraphicsHistoryDownload(std::span<const std::uint32_t> slots,
                                           std::span<std::byte> pixels) noexcept;
// Waits for GPU, then uploads `pixels` (4 KiB per slot) into `slots` of the GPU history store.
[[nodiscard]] bool GraphicsHistoryUpload(std::span<const std::uint32_t> slots,
                                         std::span<const std::byte> pixels) noexcept;
// Persistently mapped readback memory filled by async RecordHistorySpill() once its fence completes.
[[nodiscard]] const std::byte* GraphicsHistoryReadbackMemory() noexcept;

} // namespace Midori
