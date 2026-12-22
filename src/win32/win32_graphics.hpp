#pragma once

#include "win32_platform.hpp" // <windows.h> with the project's defines

// DirectX-Headers (vendors/DirectX-Headers) before any SDK header, so its d3d12.h is the one used.
#include <directx/d3d12.h>
#include <directx/d3dx12_barriers.h>
#include <directx/d3dx12_core.h>
#include <directx/d3dx12_root_signature.h> // also holds the descriptor handle helpers

#include <dcomp.h>
#include <dxgi1_6.h>

// GPU zones; includes <d3d12.h> itself, so it must come after DirectX-Headers. Without TRACY_ENABLE
// its macros expand to nothing and TracyD3D12Ctx is a null void*.
#include <tracy/TracyD3D12.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "midori/graphics.hpp" // IWYU pragma: export
#include "midori/mdsl.hpp"
#include "midori/tool.hpp"

namespace Midori {

// One block copy. Mirrors HistoryOp in history.cs.hlsl.
struct HistoryGpuOp {
    std::uint32_t slot;
    std::uint32_t page;
    std::uint32_t origin; // texel origin of the block in its page, x | y << 16
    std::uint32_t swap;
};

// One child layer a composite reads. Mirrors Source in tile_blend.cs.hlsl.
struct CompositeGpuSource {
    std::uint32_t cell; // level 0
    float opacity;
    std::uint32_t blendMode;
};

struct StrokeDab;

struct GraphicsInitInfo {
    bool debugLayer; // D3D12 debug layer: validates every call, slows the CPU side
};

constexpr UINT kGraphicsFramesInFlight = 2;
constexpr UINT kSwapChainBufferCount = 3; // triple-buffered to absorb spikes; latency is bounded by MaxFrameLatency(1)
// SRVs for UI textures. A context holds its font atlas, plus the replaced one while the atlas grows.
constexpr UINT kUiTextureMax = 4 * kWindowMax;

// A composition swap chain shown in the window through DirectComposition, so it can blend with the
// desktop (premultiplied alpha). Its buffers are exactly the client area: composition swap chains
// must use DXGI_SCALING_STRETCH, which scales a smaller source region (SetSourceSize) up to the whole
// buffer, so oversized buffers would not show pixels 1:1.
struct Win32SwapChain {
    std::array<ID3D12Resource*, kSwapChainBufferCount> buffers;
    IDXGISwapChain4* swapChain; // null marks the slot free
    IDCompositionTarget* target;
    IDCompositionVisual2* visual;
    ImGuiContext* ui; // its DX12 renderer backend was initialized by GraphicsWindowInit
    HANDLE frameWait; // frame latency waitable, signaled when the swap chain can take a frame
    UINT bufferWidth; // the last non-empty client area; kept while minimized
    UINT bufferHeight;
    UINT width;       // the client area, 0 while minimized
    UINT height;
    UINT swapChainFlags;
    bool transparent; // true: DirectComposition alpha swapchain; false: opaque HWND swapchain
    bool tearing;     // true: DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING active on this swapchain
    bool needsFrame;  // content changed since the last present
    bool frameReady;  // `frameWait` was consumed and no frame presented since
};

// The win32 graphics backend's state. Owned by the main thread, like PlatformState. A window id
// indexes `windows`; window `w` owns RTVs [w * kSwapChainBufferCount, (w + 1) * kSwapChainBufferCount).
// `views` holds one SRV per atlas, then one UAV per atlas, the debug atlas SRV, the brush textures' SRVs, then the UI
// texture SRVs;
// `uiTextures` marks the used ones.
struct GraphicsState {
    std::array<Win32SwapChain, kWindowMax> windows;
    std::array<ID3D12CommandAllocator*, kGraphicsFramesInFlight> allocators;
    std::array<std::uint64_t, kGraphicsFramesInFlight> allocatorFences; // fence value of each allocator's last use
    std::array<ID3D12CommandAllocator*, kGraphicsFramesInFlight> copyAllocators;
    std::array<std::uint64_t, kGraphicsFramesInFlight> copyAllocatorFences;
    IDXGIFactory7* factory;
    IDXGIAdapter3* adapter; // the device's, for its memory; null when not found
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12GraphicsCommandList* list; // closed between submits
    ID3D12Fence* fence;
    ID3D12CommandQueue* copyQueue; // dedicated COPY engine for async tile uploads
    ID3D12GraphicsCommandList* copyList;
    ID3D12Fence* copyFence;
    ID3D12DescriptorHeap* rtvs;
    ID3D12RootSignature* tileRootSignature;      // embedded in tile.vs.hlsl
    ID3D12PipelineState* tilePipeline;
    ID3D12Resource* pageTables;                  // upload heap, kPageTableEntriesMax cells per frame in flight
    std::uint32_t* pageTablesMapped;
    ID3D12RootSignature* outlineRootSignature;   // embedded in brush_outline.vs.hlsl
    ID3D12PipelineState* outlinePipeline;
    ID3D12RootSignature* strokeRootSignature;    // embedded in stroke.cs.hlsl
    ID3D12PipelineState* strokePipeline;         // round.mdsl's, built in
    // Brushes compiled at runtime, by ToolShader index, each painting its strokes in place of strokePipeline.
    std::array<ID3D12PipelineState*, kToolShadersMax> strokeBrushPipelines;
    std::array<ID3D12PipelineState*, kToolShadersMax> strokeBrushReady; // compiled, waiting for GraphicsBrushUse
    ID3D12PipelineState* strokeBrushRetired;     // replaced, released once the GPU passes strokeBrushRetiredFence
    ID3D12RootSignature* transformRootSignature; // embedded in transform.cs.hlsl
    ID3D12PipelineState* transformPipeline;
    ID3D12RootSignature* liquifyRootSignature;   // embedded in liquify.cs.hlsl
    ID3D12PipelineState* liquifyPipeline;
    ID3D12RootSignature* colorAdjustRootSignature; // embedded in color_adjust.cs.hlsl
    ID3D12PipelineState* colorAdjustPipeline;
    ID3D12RootSignature* mipRootSignature;       // embedded in tile_mip.cs.hlsl
    ID3D12PipelineState* mipPipeline;
    ID3D12RootSignature* compositeRootSignature; // embedded in tile_blend.cs.hlsl
    ID3D12PipelineState* compositePipeline;
    ID3D12Resource* compositeSources;            // upload heap, kCompositeSourcesMax per frame in flight
    CompositeGpuSource* compositeSourcesMapped;
    ID3D12RootSignature* historyRootSignature;   // embedded in history.cs.hlsl
    ID3D12PipelineState* historyPipeline;
    ID3D12Resource* historyStore;                // default heap, `historySlotCapacity` blocks
    ID3D12Resource* historyOps;                  // upload heap, `historySlotCapacity` ops per frame in flight
    HistoryGpuOp* historyOpsMapped;
    std::uint32_t historySlotCapacity;           // current GPU historyStore capacity in 4 KiB slots
    ID3D12Resource* historyReadback;             // persistently mapped readback buffer for history spills/downloads
    std::byte* historyReadbackMapped;
    std::size_t historyReadbackCapacity;
    ID3D12Resource* historyUpload;               // persistently mapped upload buffer for history reloads
    std::byte* historyUploadMapped;
    std::size_t historyUploadCapacity;
    ID3D12Resource* strokeDabs;                  // upload heap, kStrokeDabMax dabs per frame in flight
    StrokeDab* strokeDabsMapped;
    ID3D12Resource* strokeBrush;                 // upload heap, one Brush cbuffer per frame in flight
    std::byte* strokeBrushMapped;
    std::array<std::array<ID3D12Resource*, kMdslTexturesMax>, kToolShadersMax> brushTextures; // null: none
    ID3D12DescriptorHeap* views;                 // shader visible: the tile pool SRVs and UAVs, then UI textures
    // Texture2DArray per atlas, one slice per cell; null until created, in order.
    std::array<ID3D12Resource*, kTileAtlasMax> tilePools;
    // Dedicated R8_UNORM mip-0-only selection atlases (256 slices = 16 MiB each).
    std::array<ID3D12Resource*, kSelectionAtlasMax> selectionPools;
    // Slices currently being written by async COPY queue uploads; skipped by DIRECT TilePoolsTransition so both
    // queues run in parallel without subresource state hazards.
    std::array<std::uint64_t, kTileAtlasMax> tilePoolCopyBusy;
    std::array<std::array<std::uint64_t, kSelectionAtlasChunks>, kSelectionAtlasMax> selPoolCopyBusy;
    std::vector<D3D12_RESOURCE_BARRIER> tilePoolBarriers;
    D3D12_RESOURCE_STATES tilePoolsState; // current DIRECT state of non-busy tile pool slices (COMMON between submits)
    ID3D12Resource* tileAtlasDebug;      // Texture2D of one color atlas's cells, created on first use
    ID3D12Resource* selectionAtlasDebug; // Texture2D of one R8 selection atlas's slices, created on first use
    ID3D12Resource* tileUploads;    // upload heap, kTileTransferSlots tiles
    ID3D12Resource* tileDownloads;  // readback heap, kTileTransferSlots tiles
    std::byte* tileUploadsMapped;
    std::byte* tileDownloadsMapped;
    IDCompositionDesktopDevice* composition;
    TracyD3D12Ctx gpuProfiler;  // timestamp queries on `queue`, collected after each submit
    TracyD3D12Ctx copyProfiler; // timestamp queries on `copyQueue`, collected after each submit
    std::uint64_t fenceValue;   // last value signaled on `queue`
    std::uint64_t copyFenceValue; // last value signaled on `copyQueue`
    std::uint64_t strokeBrushRetiredFence;
    UINT rtvIncrement;
    UINT viewIncrement;
    UINT allocatorIndex;
    std::array<bool, kUiTextureMax> uiTextures;
    TileAtlas tileAtlasDebugAtlas;           // the color atlas `tileAtlasDebug` shows
    SelectionAtlas selectionAtlasDebugAtlas; // the selection atlas `selectionAtlasDebug` shows
    bool tileAtlasDebugRequested;            // a UI frame shows `tileAtlasDebug`; the next record refreshes it
    bool selectionAtlasDebugRequested;       // a UI frame shows `selectionAtlasDebug`; the next record refreshes it
    bool tearingSupported;                   // DXGI_FEATURE_PRESENT_ALLOW_TEARING supported by adapter/OS
    // Per canvas view: its page table did not fit last time it was drawn, which was logged once.
    std::array<bool, kCanvasViewMax> pageTableOverflow;
};

// Fills `handles` with the frame waitables of the windows that need a frame and are not ready for one
// yet, and `windows` with their ids. Returns the count. The message loop waits on them with messages.
[[nodiscard]] DWORD GraphicsFrameWaitables(std::span<HANDLE, kWindowMax> handles,
                                           std::span<Window, kWindowMax> windows) noexcept;
// The message loop's wait returned this window's waitable, consuming it.
void GraphicsWindowFrameAcquired(Window window) noexcept;
// True when at least one visible window is ready to submit a frame (or no visible window exists).
[[nodiscard]] bool GraphicsAnyWindowReady() noexcept;
// True when at least one visible window has a frame requested and is waiting for its swapchain waitable.
[[nodiscard]] bool GraphicsAnyWindowPending() noexcept;
// Call on every WM_SIZE, in pixels. Presents right away: inside the modal size loop the message loop
// does not run.
[[nodiscard]] Result<void> GraphicsWindowResize(Window window, UINT width, UINT height) noexcept;

} // namespace Midori
