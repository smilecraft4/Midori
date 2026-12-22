#include "midori/history.hpp"

#include "midori/arena.hpp"

#include "midori/app.hpp"
#include "midori/graphics.hpp"
#include "midori/layer.hpp"
#include "midori/log.hpp"
#include "midori/stroke.hpp"
#include "midori/tile.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <span>
#include <utility>
#include <vector>

#include <mdbx.h>
#include <qoi.h>
#include <tracy/Tracy.hpp>

namespace Midori {

namespace {

// How many updates a step waits for its tiles to stream in before the pending steps are dropped.
constexpr std::uint32_t kHistoryWaitUpdates = 300;
// Max 32x32 blocks encoded in a single QOI call (64 blocks = 256x256 pixels, matching MidoriQoiBuffer).
constexpr std::uint32_t kHistoryQoiChunkBlocks = 64;
constexpr std::size_t kHistoryFileSizeMax = std::size_t{16} << 30;
constexpr std::size_t kHistoryFileGrowth = std::size_t{4} << 20;
constexpr std::intptr_t kHistoryFilePageSize = 16384;

[[nodiscard]] std::filesystem::path HistoryEnvPath(const MDBX_env* env) noexcept {
#if defined(_WIN32)
    const wchar_t* path = nullptr;
    return mdbx_env_get_pathW(env, &path) == MDBX_SUCCESS ? std::filesystem::path(path) : std::filesystem::path();
#else
    const char* path = nullptr;
    return mdbx_env_get_path(env, &path) == MDBX_SUCCESS ? std::filesystem::path(path) : std::filesystem::path();
#endif
}

[[nodiscard]] bool HistoryDiskEnsureOpen() noexcept {
    HistoryPoolState& pool = gAppState.historyPool;
    if (pool.diskCache.env) {
        return true;
    }
    ZoneScopedN("HistoryDiskOpen");
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return false;
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::array<char, 64> name{};
    std::format_to_n(name.data(), name.size() - 1, "midori-{}-history.cache", stamp);
    const std::filesystem::path path = dir / name.data();

    CanvasFile file{};
    const auto fail = [&file](const char* what, int rc) {
        MIDORI_LOG_WARN("history disk cache: {} failed ({})", what, mdbx_strerror(rc));
        if (file.env) {
            mdbx_env_close(file.env);
        }
        return false;
    };
    if (const int rc = mdbx_env_create(&file.env); rc != MDBX_SUCCESS) {
        return fail("mdbx_env_create", rc);
    }
    if (const int rc = mdbx_env_set_maxdbs(file.env, 1); rc != MDBX_SUCCESS) {
        return fail("mdbx_env_set_maxdbs", rc);
    }
    if (const int rc = mdbx_env_set_geometry(file.env, -1, -1, kHistoryFileSizeMax, kHistoryFileGrowth, -1,
                                             kHistoryFilePageSize);
        rc != MDBX_SUCCESS) {
        return fail("mdbx_env_set_geometry", rc);
    }
#if defined(_WIN32)
    const int openRc =
        mdbx_env_openW(file.env, path.c_str(), MDBX_NOSUBDIR | MDBX_EXCLUSIVE | MDBX_UTTERLY_NOSYNC, 0644);
#else
    const int openRc =
        mdbx_env_open(file.env, path.c_str(), MDBX_NOSUBDIR | MDBX_EXCLUSIVE | MDBX_UTTERLY_NOSYNC, 0644);
#endif
    if (openRc != MDBX_SUCCESS) {
        return fail("mdbx_env_open", openRc);
    }
    MDBX_txn* txn = nullptr;
    if (const int rc = mdbx_txn_begin(file.env, nullptr, MDBX_TXN_READWRITE, &txn); rc != MDBX_SUCCESS) {
        return fail("mdbx_txn_begin", rc);
    }
    if (const int rc = mdbx_dbi_open(txn, "history", MDBX_INTEGERKEY | MDBX_CREATE, &file.tilesDbi);
        rc != MDBX_SUCCESS) {
        mdbx_txn_abort(txn);
        return fail("mdbx_dbi_open", rc);
    }
    if (const int rc = mdbx_txn_commit(txn); rc != MDBX_SUCCESS) {
        return fail("mdbx_txn_commit", rc);
    }
    pool.diskCache = file;
    return true;
}

void HistoryDiskDelete(std::uint64_t sequence, std::uint32_t diskBytes) noexcept {
    HistoryPoolState& pool = gAppState.historyPool;
    if (diskBytes == 0) {
        return;
    }
    pool.diskQoiBytes = pool.diskQoiBytes >= diskBytes ? pool.diskQoiBytes - diskBytes : 0;
    if (!pool.diskCache.env) {
        return;
    }
    MDBX_txn* txn = nullptr;
    if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_READWRITE, &txn) != MDBX_SUCCESS) {
        return;
    }
    MDBX_val key{.iov_base = &sequence, .iov_len = sizeof(sequence)};
    mdbx_del(txn, pool.diskCache.tilesDbi, &key, nullptr);
    mdbx_txn_commit(txn);
}

[[nodiscard]] bool HistoryQoiEncodeBlocks(std::span<const std::byte> rawPixels, std::uint32_t blockCount,
                                          std::vector<std::byte>& outBlob) noexcept {
    ZoneScopedN("HistoryQoiEncode");
    outBlob.clear();
    const std::uint32_t chunkCount = (blockCount + kHistoryQoiChunkBlocks - 1) / kHistoryQoiChunkBlocks;
    outBlob.resize(sizeof(std::uint32_t));
    std::memcpy(outBlob.data(), &chunkCount, sizeof(chunkCount));
    for (std::uint32_t offset = 0; offset < blockCount; offset += kHistoryQoiChunkBlocks) {
        const std::uint32_t count = std::min(kHistoryQoiChunkBlocks, blockCount - offset);
        const qoi_desc desc{
            .width = kTileAtlasBlockSize,
            .height = kTileAtlasBlockSize * count,
            .channels = 4,
            .colorspace = QOI_SRGB,
        };
        int encodedLen = 0;
        const void* encoded =
            qoi_encode(rawPixels.data() + (std::size_t{offset} * kHistoryBlockBytes), &desc, &encodedLen);
        if (!encoded || encodedLen <= 0) {
            return false;
        }
        const auto chunkLen = static_cast<std::uint32_t>(encodedLen);
        const std::size_t pos = outBlob.size();
        outBlob.resize(pos + sizeof(chunkLen) + chunkLen);
        std::memcpy(outBlob.data() + pos, &chunkLen, sizeof(chunkLen));
        std::memcpy(outBlob.data() + pos + sizeof(chunkLen), encoded, chunkLen);
    }
    return true;
}

[[nodiscard]] bool HistoryQoiDecodeBlocks(std::span<const std::byte> blob, std::uint32_t blockCount,
                                          std::span<std::byte> outRawPixels) noexcept {
    ZoneScopedN("HistoryQoiDecode");
    if (blob.size() < sizeof(std::uint32_t) || outRawPixels.size() != std::size_t{blockCount} * kHistoryBlockBytes) {
        return false;
    }
    std::uint32_t chunkCount = 0;
    std::memcpy(&chunkCount, blob.data(), sizeof(chunkCount));
    std::size_t pos = sizeof(chunkCount);
    std::uint32_t decodedBlocks = 0;
    for (std::uint32_t c = 0; c < chunkCount; ++c) {
        if (pos + sizeof(std::uint32_t) > blob.size()) {
            return false;
        }
        std::uint32_t chunkLen = 0;
        std::memcpy(&chunkLen, blob.data() + pos, sizeof(chunkLen));
        pos += sizeof(chunkLen);
        if (pos + chunkLen > blob.size()) {
            return false;
        }
        qoi_desc desc{};
        const void* decoded = qoi_decode(blob.data() + pos, static_cast<int>(chunkLen), &desc, 4);
        pos += chunkLen;
        if (!decoded || desc.width != kTileAtlasBlockSize || (desc.height % kTileAtlasBlockSize) != 0) {
            return false;
        }
        const std::uint32_t count = desc.height / kTileAtlasBlockSize;
        if (decodedBlocks + count > blockCount) {
            return false;
        }
        std::memcpy(outRawPixels.data() + (std::size_t{decodedBlocks} * kHistoryBlockBytes), decoded,
                    std::size_t{count} * kHistoryBlockBytes);
        decodedBlocks += count;
    }
    return decodedBlocks == blockCount;
}

// Spills one VRAM history record to the QOI-compressed disk cache and frees its GPU slots.
[[nodiscard]] bool HistorySpillRecord(CanvasState& canvas, HistoryRecord& record) noexcept {
    if (record.blockCount == 0 || record.diskBytes != 0) {
        return false;
    }
    if (!HistoryDiskEnsureOpen()) {
        return false;
    }
    ZoneScopedN("HistorySpillRecord");
    HistoryPoolState& pool = gAppState.historyPool;
    HistoryState& history = canvas.history;

    Arena& scratch = ArenaThreadScratch();
    ArenaScope scratchScope(scratch);
    std::span<std::uint32_t> slots = ArenaPushArray<std::uint32_t>(scratch, record.blockCount);
    for (std::uint32_t i = 0; i < record.blockCount; ++i) {
        slots[i] = history.blocks[record.firstBlock + i].slot;
    }
    std::span<std::byte> rawPixels =
        ArenaPushArray<std::byte>(scratch, std::size_t{record.blockCount} * kHistoryBlockBytes);
    if (slots.empty() || rawPixels.empty() || !GraphicsHistoryDownload(slots, rawPixels)) {
        return false;
    }
    std::vector<std::byte> blob;
    if (!HistoryQoiEncodeBlocks(rawPixels, record.blockCount, blob)) {
        return false;
    }
    MDBX_txn* txn = nullptr;
    if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_READWRITE, &txn) != MDBX_SUCCESS) {
        return false;
    }
    std::uint64_t seqKey = record.sequence;
    MDBX_val key{.iov_base = &seqKey, .iov_len = sizeof(seqKey)};
    MDBX_val val{.iov_base = blob.data(), .iov_len = blob.size()};
    if (mdbx_put(txn, pool.diskCache.tilesDbi, &key, &val, MDBX_UPSERT) != MDBX_SUCCESS
        || mdbx_txn_commit(txn) != MDBX_SUCCESS) {
        mdbx_txn_abort(txn);
        return false;
    }
    for (std::uint32_t i = 0; i < record.blockCount; ++i) {
        pool.freeSlots.push_back(history.blocks[record.firstBlock + i].slot);
        history.blocks[record.firstBlock + i].slot = kHistorySlotInvalid;
    }
    record.diskBytes = static_cast<std::uint32_t>(blob.size());
    pool.diskQoiBytes += record.diskBytes;
    return true;
}

// Spills the oldest VRAM record (with blocks) across all canvases, optionally skipping `excludeSequence`.
[[nodiscard]] bool HistorySpillOldest(std::uint64_t excludeSequence = std::numeric_limits<std::uint64_t>::max()) noexcept {
    const HistorySpillState& spill = gAppState.historyPool.spill;
    const std::uint64_t inFlightSeq =
        spill.stage != HistorySpillStage::Idle ? spill.sequence : std::numeric_limits<std::uint64_t>::max();
    CanvasState* bestCanvas = nullptr;
    HistoryRecord* bestRecord = nullptr;
    for (CanvasState& canvas : gAppState.canvases) {
        if (canvas.id == kCanvasInvalid) {
            continue;
        }
        for (HistoryRecord& rec : canvas.history.records) {
            if (rec.blockCount == 0 || rec.diskBytes != 0 || rec.sequence == excludeSequence
                || rec.sequence == inFlightSeq) {
                continue;
            }
            if (!bestRecord || rec.sequence < bestRecord->sequence) {
                bestCanvas = &canvas;
                bestRecord = &rec;
            }
        }
    }
    return bestRecord && HistorySpillRecord(*bestCanvas, *bestRecord);
}

// Advances the non-blocking background VRAM -> QOI disk spill pipeline (proactively triggered at >= 75% VRAM).
void HistorySpillPoll() noexcept {
    HistoryPoolState& pool = gAppState.historyPool;
    HistorySpillState& spill = pool.spill;

    if (spill.stage == HistorySpillStage::Copying) {
        if (GraphicsCompletedFence() < spill.fence) {
            return;
        }
        const std::byte* mapped = GraphicsHistoryReadbackMemory();
        const std::size_t bytes = spill.slots.size() * kHistoryBlockBytes;
        if (!mapped || bytes == 0) {
            spill.stage = HistorySpillStage::Idle;
            spill.slots.clear();
            return;
        }
        spill.rawPixels.resize(bytes);
        std::memcpy(spill.rawPixels.data(), mapped, bytes);
        spill.blob.clear();
        spill.encodeOk = false;
        spill.encodeDone.store(false, std::memory_order_relaxed);
        spill.stage = HistorySpillStage::Encoding;
        const std::uint32_t blockCount = static_cast<std::uint32_t>(spill.slots.size());
        spill.encodeThread = std::thread([&spill, blockCount]() noexcept {
            spill.encodeOk = HistoryQoiEncodeBlocks(spill.rawPixels, blockCount, spill.blob);
            spill.encodeDone.store(true, std::memory_order_release);
        });
        return;
    }

    if (spill.stage == HistorySpillStage::Encoding) {
        if (!spill.encodeDone.load(std::memory_order_acquire)) {
            return;
        }
        if (spill.encodeThread.joinable()) {
            spill.encodeThread.join();
        }
        spill.rawPixels.clear();
        if (spill.encodeOk && spill.canvas < kCanvasMax && gAppState.canvases[spill.canvas].id == spill.canvas
            && HistoryDiskEnsureOpen()) {
            CanvasState& canvas = gAppState.canvases[spill.canvas];
            for (HistoryRecord& rec : canvas.history.records) {
                if (rec.sequence != spill.sequence || rec.diskBytes != 0 || rec.blockCount != spill.slots.size()) {
                    continue;
                }
                MDBX_txn* txn = nullptr;
                if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_READWRITE, &txn) == MDBX_SUCCESS) {
                    std::uint64_t seqKey = rec.sequence;
                    MDBX_val key{.iov_base = &seqKey, .iov_len = sizeof(seqKey)};
                    MDBX_val val{.iov_base = spill.blob.data(), .iov_len = spill.blob.size()};
                    if (mdbx_put(txn, pool.diskCache.tilesDbi, &key, &val, MDBX_UPSERT) == MDBX_SUCCESS
                        && mdbx_txn_commit(txn) == MDBX_SUCCESS) {
                        for (std::uint32_t i = 0; i < rec.blockCount; ++i) {
                            const std::uint32_t slot = canvas.history.blocks[rec.firstBlock + i].slot;
                            if (slot != kHistorySlotInvalid) {
                                pool.freeSlots.push_back(slot);
                                canvas.history.blocks[rec.firstBlock + i].slot = kHistorySlotInvalid;
                            }
                        }
                        rec.diskBytes = static_cast<std::uint32_t>(spill.blob.size());
                        pool.diskQoiBytes += rec.diskBytes;
                    } else {
                        mdbx_txn_abort(txn);
                    }
                }
                break;
            }
        }
        spill.blob.clear();
        spill.slots.clear();
        spill.canvas = kCanvasInvalid;
        spill.sequence = 0;
        spill.stage = HistorySpillStage::Idle;
        return;
    }

    if (spill.stage != HistorySpillStage::Idle || gAppState.historyDiskBudgetMb == 0 || pool.slotCapacity == 0) {
        return;
    }
    const std::uint32_t usedSlots = pool.slotCapacity >= pool.freeSlots.size()
                                      ? pool.slotCapacity - static_cast<std::uint32_t>(pool.freeSlots.size())
                                      : 0u;
    if (std::uint64_t{usedSlots} * 4 < std::uint64_t{pool.slotCapacity} * 3) {
        return;
    }
    CanvasState* bestCanvas = nullptr;
    HistoryRecord* bestRecord = nullptr;
    for (CanvasState& canvas : gAppState.canvases) {
        if (canvas.id == kCanvasInvalid) {
            continue;
        }
        for (HistoryRecord& rec : canvas.history.records) {
            if (rec.blockCount == 0 || rec.diskBytes != 0) {
                continue;
            }
            if (!bestRecord || rec.sequence < bestRecord->sequence) {
                bestCanvas = &canvas;
                bestRecord = &rec;
            }
        }
    }
    if (!bestRecord) {
        return;
    }
    spill.slots.resize(bestRecord->blockCount);
    for (std::uint32_t i = 0; i < bestRecord->blockCount; ++i) {
        spill.slots[i] = bestCanvas->history.blocks[bestRecord->firstBlock + i].slot;
    }
    spill.canvas = bestCanvas->id;
    spill.sequence = bestRecord->sequence;
    spill.stage = HistorySpillStage::Queued;
}

// Frees the slots, disk entries, and cells of records [first, end), leaving the records in place.
void HistoryRecordsFree(HistoryState& history, std::size_t first, std::size_t end) noexcept {
    ZoneScopedN("HistoryRecordsFree");
    for (std::size_t r = first; r < end; ++r) {
        const HistoryRecord& record = history.records[r];
        if (record.diskBytes > 0) {
            HistoryDiskDelete(record.sequence, record.diskBytes);
        } else {
            for (std::uint32_t i = record.firstBlock; i < record.firstBlock + record.blockCount; ++i) {
                if (history.blocks[i].slot != kHistorySlotInvalid) {
                    gAppState.historyPool.freeSlots.push_back(history.blocks[i].slot);
                }
            }
        }
        for (std::uint32_t i = record.firstTile; i < record.firstTile + record.tileCount; ++i) {
            if (history.tiles[i].cell != kTileAtlasCellInvalid) {
                TileAtlasCellFree(history.tiles[i].cell);
            }
        }
    }
}

// Drops records [current, end).
void HistoryRedoDrop(HistoryState& history) noexcept {
    ZoneScopedN("HistoryRedoDrop");
    if (history.current == history.records.size()) {
        return;
    }
    HistoryRecordsFree(history, history.current, history.records.size());
    const HistoryRecord& first = history.records[history.current];
    history.blocks.resize(first.firstBlock);
    history.tiles.resize(first.firstTile);
    history.layers.resize(first.firstLayer);
    history.orders.resize(first.firstOrder);
    history.records.resize(history.current);
    history.pending = std::min(history.pending, 0);
    if (history.savedCurrent > static_cast<std::int32_t>(history.current)) {
        history.savedCurrent = -1;
    }
}

// Deleted layers no record can bring back lose their tiles; the next save deletes them from the file and frees their
// ids.
void HistoryLayersPurge(CanvasState& canvas) noexcept {
    ZoneScopedN("HistoryLayersPurge");
    std::array<bool, kLayerMax> named{};
    for (const HistoryLayer& layer : canvas.history.layers) {
        named[layer.id] = true;
    }
    std::array<bool, kLayerMax> purged{};
    bool any = false;
    for (Layer id = 0; id < canvas.largestLayer; ++id) {
        LayerState& layer = canvas.layers[id];
        if (!named[id] && HasAnyFlag(layer.flags, LayerFlags::Deleted)
            && !HasAnyFlag(layer.flags, LayerFlags::Purged)) {
            layer.flags |= LayerFlags::Purged;
            purged[id] = true;
            any = true;
        }
    }
    if (!any) {
        return;
    }
    std::vector<TileKey> keys;
    for (const TileState& tile : canvas.tiles) {
        if (purged[TileKeyLayer(tile.key)]) {
            keys.push_back(tile.key);
        }
    }
    // Deleting a level-0 tile deletes its level 1-3 tiles, which may come later in `keys`: deleting those does nothing.
    for (const TileKey key : keys) {
        const Tile tile{
            .canvas = canvas.id, .mip = TileKeyMip(key), .layer = TileKeyLayer(key), .gridPos = TileKeyGridPos(key)};
        if (!TileDelete(tile)) {
            MIDORI_LOG_WARN("history: tile {:#018x} of a purged layer not deleted", key);
        }
    }
}

// Drops the oldest record of any canvas: when its canvas has nothing left to undo, every record of it, since each
// one only redoes onto the one before. False when no canvas has a record.
[[nodiscard]] bool HistoryDropOldest() noexcept {
    ZoneScopedN("HistoryDropOldest");
    CanvasState* oldest = nullptr;
    for (CanvasState& canvas : gAppState.canvases) {
        const HistoryState& history = canvas.history;
        if (canvas.id != kCanvasInvalid && !history.records.empty()
            && (!oldest || history.records.front().sequence < oldest->history.records.front().sequence)) {
            oldest = &canvas;
        }
    }
    if (!oldest) {
        return false;
    }
    HistoryState& history = oldest->history;
    const std::size_t count = history.current == 0 ? history.records.size() : 1;
    HistoryRecordsFree(history, 0, count);
    const bool all = count == history.records.size();
    const std::uint32_t dropBlocks =
        all ? static_cast<std::uint32_t>(history.blocks.size()) : history.records[count].firstBlock;
    const std::uint32_t dropTiles =
        all ? static_cast<std::uint32_t>(history.tiles.size()) : history.records[count].firstTile;
    const std::uint32_t dropLayers =
        all ? static_cast<std::uint32_t>(history.layers.size()) : history.records[count].firstLayer;
    const std::uint32_t dropOrders =
        all ? static_cast<std::uint32_t>(history.orders.size()) : history.records[count].firstOrder;
    history.blocks.erase(history.blocks.begin(), history.blocks.begin() + dropBlocks);
    history.tiles.erase(history.tiles.begin(), history.tiles.begin() + dropTiles);
    history.layers.erase(history.layers.begin(), history.layers.begin() + dropLayers);
    history.orders.erase(history.orders.begin(), history.orders.begin() + dropOrders);
    history.records.erase(history.records.begin(), history.records.begin() + static_cast<std::ptrdiff_t>(count));
    for (HistoryRecord& record : history.records) {
        record.firstBlock -= dropBlocks;
        record.firstTile -= dropTiles;
        record.firstLayer -= dropLayers;
        record.firstOrder -= dropOrders;
    }
    history.current -= std::min(history.current, static_cast<std::uint32_t>(count));
    if (history.savedCurrent >= 0) {
        history.savedCurrent = history.savedCurrent < static_cast<std::int32_t>(count)
                                 ? -1
                                 : history.savedCurrent - static_cast<std::int32_t>(count);
    }
    history.pending = std::clamp(history.pending, -static_cast<std::int32_t>(history.current),
                                 static_cast<std::int32_t>(history.records.size() - history.current));
    HistoryLayersPurge(*oldest);
    return true;
}

void HistoryEnforceDiskBudget() noexcept {
    const std::uint64_t limitBytes = std::uint64_t{gAppState.historyDiskBudgetMb} * 1024ull * 1024ull;
    while (gAppState.historyPool.diskQoiBytes > limitBytes && HistoryDropOldest()) {}
}

// Restores a spilled Disk (QOI) record back into VRAM slots so HistoryUpdate can apply its GPU swap.
[[nodiscard]] bool HistoryRestoreRecord(CanvasState& canvas, HistoryRecord& record) noexcept {
    if (record.diskBytes == 0 || record.blockCount == 0) {
        return true;
    }
    ZoneScopedN("HistoryRestoreRecord");
    HistoryPoolState& pool = gAppState.historyPool;
    if (!pool.diskCache.env || record.blockCount > pool.slotCapacity) {
        return false;
    }
    const std::uint64_t seqKey = record.sequence;
    const std::uint32_t blockCount = record.blockCount;
    const std::uint32_t firstBlock = record.firstBlock;
    const std::uint32_t diskBytes = record.diskBytes;
    while (pool.freeSlots.size() < blockCount) {
        if (!HistorySpillOldest(seqKey)) {
            return false;
        }
    }

    MDBX_txn* txn = nullptr;
    if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_RDONLY, &txn) != MDBX_SUCCESS) {
        return false;
    }
    std::uint64_t keyCopy = seqKey;
    MDBX_val key{.iov_base = &keyCopy, .iov_len = sizeof(keyCopy)};
    MDBX_val val{};
    const int rc = mdbx_get(txn, pool.diskCache.tilesDbi, &key, &val);
    if (rc != MDBX_SUCCESS) {
        mdbx_txn_abort(txn);
        return false;
    }
    std::vector<std::byte> rawPixels(std::size_t{blockCount} * kHistoryBlockBytes);
    const bool decoded = HistoryQoiDecodeBlocks(
        std::span<const std::byte>(static_cast<const std::byte*>(val.iov_base), val.iov_len), blockCount, rawPixels);
    mdbx_txn_abort(txn);
    if (!decoded) {
        return false;
    }

    std::vector<std::uint32_t> slots(blockCount);
    for (std::uint32_t i = 0; i < blockCount; ++i) {
        slots[i] = pool.freeSlots.back();
        pool.freeSlots.pop_back();
    }
    if (!GraphicsHistoryUpload(slots, rawPixels)) {
        for (const std::uint32_t slot : slots) {
            pool.freeSlots.push_back(slot);
        }
        return false;
    }
    for (std::uint32_t i = 0; i < blockCount; ++i) {
        canvas.history.blocks[firstBlock + i].slot = slots[i];
    }
    HistoryDiskDelete(seqKey, diskBytes);
    record.diskBytes = 0;
    HistoryEnforceDiskBudget();
    return true;
}

// Swaps an oversized Disk (QOI) record (`record.blockCount > pool.slotCapacity`) with live canvas tiles in chunks
// of `pool.slotCapacity` slots, re-encoding the swapped blocks back to Disk (QOI) for redo.
[[nodiscard]] bool HistorySwapOversizedDiskRecord(CanvasState& state, HistoryRecord& record,
                                                  std::span<const HistoryBlock> blocks) noexcept {
    ZoneScopedN("HistorySwapOversizedDiskRecord");
    HistoryPoolState& pool = gAppState.historyPool;
    if (!pool.diskCache.env || pool.slotCapacity == 0 || blocks.empty()) {
        return false;
    }
    const std::uint64_t seqKey = record.sequence;
    const std::uint32_t blockCount = static_cast<std::uint32_t>(blocks.size());
    const std::uint32_t oldDiskBytes = record.diskBytes;

    // 1. Read & QOI-decode the stored blocks.
    MDBX_txn* rtxn = nullptr;
    if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_RDONLY, &rtxn) != MDBX_SUCCESS) {
        return false;
    }
    std::uint64_t keyCopy = seqKey;
    MDBX_val key{.iov_base = &keyCopy, .iov_len = sizeof(keyCopy)};
    MDBX_val val{};
    if (mdbx_get(rtxn, pool.diskCache.tilesDbi, &key, &val) != MDBX_SUCCESS) {
        mdbx_txn_abort(rtxn);
        return false;
    }
    std::vector<std::byte> oldPixels(std::size_t{blockCount} * kHistoryBlockBytes);
    const bool decoded = HistoryQoiDecodeBlocks(
        std::span<const std::byte>(static_cast<const std::byte*>(val.iov_base), val.iov_len), blockCount, oldPixels);
    mdbx_txn_abort(rtxn);
    if (!decoded) {
        return false;
    }

    // 2. Spill existing VRAM records so we have a scratch chunk in `pool.freeSlots`.
    while (pool.freeSlots.size() < pool.slotCapacity && HistorySpillOldest(seqKey)) {}
    const std::uint32_t chunkCap = static_cast<std::uint32_t>(pool.freeSlots.size());
    if (chunkCap == 0) {
        return false;
    }

    // 3. Ensure every destination tile exists and resolve its cell.
    std::vector<TileAtlasCell> cells(blockCount, kTileAtlasCellInvalid);
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        auto found = state.tileIndices.find(blocks[i].key);
        if (found == state.tileIndices.end()) {
            const bool isSel = TileKeyLayer(blocks[i].key) == state.selection && TileKeyMip(blocks[i].key) == 0;
            const TileAtlasCell cell = isSel ? SelectionAtlasCellTake(state.id, blocks[i].key, true)
                                             : TileAtlasCellTake(0, state.id, blocks[i].key, true);
            if (cell == kTileAtlasCellInvalid) {
                continue;
            }
            TileState& recreated = TileInsert(state, blocks[i].key, cell);
            recreated.flags |= TileFlags::Loaded | TileFlags::Editable;
            TileAtlasCellSyncPinned(recreated);
            std::erase(state.tileDeletes, blocks[i].key);
            found = state.tileIndices.find(blocks[i].key);
        }
        cells[i] = state.tiles[found->second].cell;
    }

    // 4. Stream swap in chunks of `chunkCap` slots (borrow freeSlots[0..chunkCount)).
    std::vector<std::byte> swappedPixels(std::size_t{blockCount} * kHistoryBlockBytes);
    for (std::uint32_t offset = 0; offset < blockCount; offset += chunkCap) {
        const std::uint32_t count = std::min(chunkCap, blockCount - offset);
        const std::span<const std::uint32_t> chunkSlots(pool.freeSlots.data(), count);
        const std::span<const std::byte> srcBytes(oldPixels.data() + (std::size_t{offset} * kHistoryBlockBytes),
                                                  std::size_t{count} * kHistoryBlockBytes);
        const std::span<std::byte> dstBytes(swappedPixels.data() + (std::size_t{offset} * kHistoryBlockBytes),
                                            std::size_t{count} * kHistoryBlockBytes);
        if (!GraphicsHistoryUpload(chunkSlots, srcBytes)) {
            return false;
        }
        pool.ops.clear();
        pool.ops.reserve(count);
        for (std::uint32_t j = 0; j < count; ++j) {
            if (cells[offset + j] != kTileAtlasCellInvalid) {
                pool.ops.push_back(HistoryOp{
                    .slot = chunkSlots[j],
                    .cell = cells[offset + j],
                    .block = blocks[offset + j].block,
                    .swap = true,
                });
            }
        }
        std::ranges::sort(pool.ops, {}, &HistoryOp::cell);
        if (!GraphicsHistoryDownload(chunkSlots, dstBytes)) {
            pool.ops.clear();
            return false;
        }
    }

    // 5. Re-encode swapped blocks back to Disk (QOI) for redo.
    std::vector<std::byte> newBlob;
    if (HistoryQoiEncodeBlocks(swappedPixels, blockCount, newBlob)) {
        MDBX_txn* wtxn = nullptr;
        if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_READWRITE, &wtxn) == MDBX_SUCCESS) {
            std::uint64_t wkeyCopy = seqKey;
            MDBX_val wkey{.iov_base = &wkeyCopy, .iov_len = sizeof(wkeyCopy)};
            MDBX_val wval{.iov_base = newBlob.data(), .iov_len = newBlob.size()};
            if (mdbx_put(wtxn, pool.diskCache.tilesDbi, &wkey, &wval, MDBX_UPSERT) == MDBX_SUCCESS
                && mdbx_txn_commit(wtxn) == MDBX_SUCCESS) {
                pool.diskQoiBytes = pool.diskQoiBytes >= oldDiskBytes ? pool.diskQoiBytes - oldDiskBytes : 0;
                record.diskBytes = static_cast<std::uint32_t>(newBlob.size());
                pool.diskQoiBytes += record.diskBytes;
            } else {
                mdbx_txn_abort(wtxn);
            }
        }
    }

    // 6. Mark all touched tiles modified and dirty their mips/composites.
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (i + 1 < blocks.size() && blocks[i + 1].key == blocks[i].key) {
            continue;
        }
        if (const auto found = state.tileIndices.find(blocks[i].key); found != state.tileIndices.end()) {
            TileState& tile = state.tiles[found->second];
            tile.flags = (tile.flags | TileFlags::Modified) & ~TileFlags::CachedDisk;
            TileAtlasCellSyncPinned(tile);
            ++tile.edits;
            std::erase(state.mipBuilds, blocks[i].key);
            TileMipsDelete(state.id, blocks[i].key);
            LayerCompositesTouch(state, blocks[i].key);
        }
    }
    HistoryEnforceDiskBudget();
    return true;
}

// Puts the layers and the order back as they were before the record, or after it.
void HistoryLayersApply(CanvasState& canvas, const HistoryRecord& record, bool undo) noexcept {
    ZoneScopedN("HistoryLayersApply");
    const HistoryState& history = canvas.history;
    for (std::uint32_t i = record.firstLayer; i < record.firstLayer + record.layerCount; ++i) {
        const HistoryLayer& entry = history.layers[i];
        LayerState& layer = canvas.layers[entry.id];
        // Counted live, whatever the record holds.
        const std::uint32_t tileCount = layer.tileCount;
        layer = undo ? entry.before : entry.after;
        layer.tileCount = tileCount;
        layer.flags |= LayerFlags::Dirty;
        canvas.layerNames[entry.id] = undo ? entry.beforeName : entry.afterName;
    }
    if (record.orderBeforeCount != 0) {
        const auto first = history.orders.begin() + record.firstOrder + (undo ? 0 : record.orderBeforeCount);
        canvas.layersOrder.assign(first, first + (undo ? record.orderBeforeCount : record.orderAfterCount));
    }
    LayersIndex(canvas);
    LayerCompositesDirty(canvas, kLayerInvalid);
    if (canvas.activeLayer == kLayerInvalid || canvas.layerHeights[canvas.activeLayer] == kLayerInvalid) {
        // The topmost layer under the root.
        canvas.activeLayer =
            canvas.layersOrder.size() > 1 ? canvas.layersOrder[canvas.layersOrder.size() - 2] : kLayerInvalid;
    }
    canvas.modified = true;
}

} // namespace

void HistoryPushStroke(StrokeState& stroke) noexcept {
    ZoneScopedN("HistoryPushStroke");
    MIDORI_ASSERT(gAppState.historyPool.ops.empty(), "history pushed with ops waiting");
    HistoryPoolState& pool = gAppState.historyPool;
    CanvasState& canvas = gAppState.canvases[stroke.canvas];
    HistoryState& history = canvas.history;
    HistoryRedoDrop(history);

    std::uint32_t needed = 0;
    for (const StrokeTile& tile : stroke.tiles) {
        if (tile.backupCell != kTileAtlasCellInvalid && !TileAtlasCellIsConstant(tile.backupCell)
            && !TileAtlasCellIsConstant(tile.cell)) {
            needed += static_cast<std::uint32_t>(std::popcount(tile.touched));
        }
    }
    const bool directToDisk = needed > pool.slotCapacity;
    if (directToDisk && (gAppState.historyDiskBudgetMb == 0 || pool.slotCapacity == 0 || !HistoryDiskEnsureOpen())) {
        // Undoing past an edit that is not recorded would put back stale blocks around it.
        MIDORI_LOG_WARN("history: stroke touches {} blocks, more than the store holds ({}) and disk cache unavailable; "
                        "history cleared",
                        needed, pool.slotCapacity);
        HistoryRecordsFree(history, 0, history.records.size());
        history = {};
        HistoryLayersPurge(canvas);
        return;
    }
    if (directToDisk) {
        // Free VRAM slots as a temporary staging chunk so we can stream backup blocks to Disk (QOI).
        while (pool.freeSlots.size() < pool.slotCapacity && HistorySpillOldest()) {}
        if (pool.freeSlots.empty()) {
            while (pool.freeSlots.empty() && HistoryDropOldest()) {}
        }
    } else {
        while (pool.freeSlots.size() < needed) {
            if (gAppState.historyDiskBudgetMb > 0 && HistorySpillOldest()) {
                continue;
            }
            if (!HistoryDropOldest()) {
                break;
            }
        }
    }
    HistoryEnforceDiskBudget();
    // What could be redone may have been all that kept a Deleted layer.
    HistoryLayersPurge(canvas);

    HistoryRecord record{
        .sequence = pool.sequence++,
        .firstBlock = static_cast<std::uint32_t>(history.blocks.size()),
        .blockCount = 0,
        .firstTile = static_cast<std::uint32_t>(history.tiles.size()),
        .tileCount = 0,
        .firstLayer = static_cast<std::uint32_t>(history.layers.size()),
        .layerCount = 0,
        .firstOrder = static_cast<std::uint32_t>(history.orders.size()),
        .orderBeforeCount = 0,
        .orderAfterCount = 0,
        .selection = stroke.layer == canvas.selection || stroke.shape == StrokeShape::Transform,
    };
    if (record.selection) {
        record.selectionBefore = stroke.selectionBefore;
        record.selectionAfter = canvas.selectionBounds;
    }
    struct DirectBlock {
        TileKey key;
        TileAtlasCell backupCell;
        std::uint8_t block;
    };
    std::vector<DirectBlock> directBlocks;
    if (directToDisk) {
        directBlocks.reserve(needed);
    }
    for (StrokeTile& tile : stroke.tiles) {
        if (tile.backupCell == kTileAtlasCellInvalid) {
            continue;
        }
        if (tile.backupCell == tile.cell) {
            if (tile.cell == kSelectionCellClear) {
                const Tile empty{
                    .canvas = stroke.canvas,
                    .mip = 0,
                    .layer = TileKeyLayer(tile.key),
                    .gridPos = TileKeyGridPos(tile.key),
                };
                if (!TileDelete(empty)) {
                    MIDORI_LOG_WARN("history: empty selection tile {:#018x} not deleted", tile.key);
                }
            }
            continue;
        }
        if (tile.backupCell == kTileAtlasCellClear || tile.backupCell == kSelectionCellClear) {
            if (tile.cell == kSelectionCellClear) {
                const Tile empty{
                    .canvas = stroke.canvas,
                    .mip = 0,
                    .layer = TileKeyLayer(tile.key),
                    .gridPos = TileKeyGridPos(tile.key),
                };
                if (!TileDelete(empty)) {
                    MIDORI_LOG_WARN("history: empty selection tile {:#018x} not deleted", tile.key);
                }
                continue;
            }
            history.tiles.push_back(HistoryTile{.key = tile.key, .cell = kTileAtlasCellInvalid});
            continue;
        }
        if (tile.cell == kSelectionCellClear) {
            history.tiles.push_back(
                HistoryTile{.key = tile.key, .cell = std::exchange(tile.backupCell, kTileAtlasCellInvalid)});
            const Tile empty{
                .canvas = stroke.canvas,
                .mip = 0,
                .layer = TileKeyLayer(tile.key),
                .gridPos = TileKeyGridPos(tile.key),
            };
            if (!TileDelete(empty)) {
                MIDORI_LOG_WARN("history: cleared selection tile {:#018x} not deleted", tile.key);
            }
            continue;
        }
        if (tile.cell == kSelectionCellSolid || tile.backupCell == kSelectionCellSolid) {
            history.tiles.push_back(
                HistoryTile{.key = tile.key, .cell = std::exchange(tile.backupCell, kTileAtlasCellInvalid)});
            continue;
        }
        for (std::uint64_t touched = tile.touched; touched != 0; touched &= touched - 1) {
            const auto block = static_cast<std::uint8_t>(std::countr_zero(touched));
            if (directToDisk) {
                directBlocks.push_back(DirectBlock{.key = tile.key, .backupCell = tile.backupCell, .block = block});
                history.blocks.push_back(HistoryBlock{.key = tile.key, .slot = kHistorySlotInvalid, .block = block});
            } else {
                const std::uint32_t slot = pool.freeSlots.back();
                pool.freeSlots.pop_back();
                history.blocks.push_back(HistoryBlock{.key = tile.key, .slot = slot, .block = block});
                pool.ops.push_back(HistoryOp{.slot = slot, .cell = tile.backupCell, .block = block, .swap = false});
            }
        }
    }
    record.blockCount = static_cast<std::uint32_t>(history.blocks.size()) - record.firstBlock;
    record.tileCount = static_cast<std::uint32_t>(history.tiles.size()) - record.firstTile;
    if (record.blockCount == 0 && record.tileCount == 0) {
        return;
    }
    if (directToDisk && !directBlocks.empty()) {
        const auto chunkCap = static_cast<std::uint32_t>(pool.freeSlots.size());
        std::vector<std::byte> rawPixels(directBlocks.size() * kHistoryBlockBytes);
        bool ok = chunkCap > 0;
        for (std::uint32_t offset = 0; ok && offset < directBlocks.size(); offset += chunkCap) {
            const std::uint32_t count =
                std::min(chunkCap, static_cast<std::uint32_t>(directBlocks.size()) - offset);
            const std::span<const std::uint32_t> chunkSlots(pool.freeSlots.data(), count);
            pool.ops.clear();
            pool.ops.reserve(count);
            for (std::uint32_t j = 0; j < count; ++j) {
                pool.ops.push_back(HistoryOp{
                    .slot = chunkSlots[j],
                    .cell = directBlocks[offset + j].backupCell,
                    .block = directBlocks[offset + j].block,
                    .swap = false,
                });
            }
            std::ranges::sort(pool.ops, {}, &HistoryOp::cell);
            const std::span<std::byte> dstBytes(rawPixels.data() + (std::size_t{offset} * kHistoryBlockBytes),
                                                std::size_t{count} * kHistoryBlockBytes);
            ok = GraphicsHistoryDownload(chunkSlots, dstBytes);
        }
        pool.ops.clear();
        std::vector<std::byte> blob;
        if (ok && HistoryQoiEncodeBlocks(rawPixels, static_cast<std::uint32_t>(directBlocks.size()), blob)) {
            MDBX_txn* txn = nullptr;
            if (mdbx_txn_begin(pool.diskCache.env, nullptr, MDBX_TXN_READWRITE, &txn) == MDBX_SUCCESS) {
                std::uint64_t seqKey = record.sequence;
                MDBX_val key{.iov_base = &seqKey, .iov_len = sizeof(seqKey)};
                MDBX_val val{.iov_base = blob.data(), .iov_len = blob.size()};
                if (mdbx_put(txn, pool.diskCache.tilesDbi, &key, &val, MDBX_UPSERT) == MDBX_SUCCESS
                    && mdbx_txn_commit(txn) == MDBX_SUCCESS) {
                    record.diskBytes = static_cast<std::uint32_t>(blob.size());
                    pool.diskQoiBytes += record.diskBytes;
                } else {
                    mdbx_txn_abort(txn);
                    ok = false;
                }
            } else {
                ok = false;
            }
        } else {
            ok = false;
        }
        if (!ok) {
            MIDORI_LOG_WARN("history: failed to write oversized record ({} blocks) to disk; history cleared",
                            directBlocks.size());
            history.blocks.resize(record.firstBlock);
            history.tiles.resize(record.firstTile);
            HistoryRecordsFree(history, 0, history.records.size());
            history = {};
            HistoryLayersPurge(canvas);
            return;
        }
    } else {
        std::ranges::sort(pool.ops, {}, &HistoryOp::cell);
    }
    history.records.push_back(record);
    ++history.current;
    HistoryEnforceDiskBudget();
}

void HistoryPushLayers(Canvas canvasId, std::span<const Layer> orderBefore, std::span<HistoryLayer> layers) noexcept {
    ZoneScopedN("HistoryPushLayers");
    CanvasState& canvas = gAppState.canvases[canvasId];
    HistoryState& history = canvas.history;
    HistoryRedoDrop(history);
    for (HistoryLayer& entry : layers) {
        entry.after = canvas.layers[entry.id];
        entry.afterName = canvas.layerNames[entry.id];
    }
    history.records.push_back(HistoryRecord{
        .sequence = gAppState.historyPool.sequence++,
        .firstBlock = static_cast<std::uint32_t>(history.blocks.size()),
        .blockCount = 0,
        .firstTile = static_cast<std::uint32_t>(history.tiles.size()),
        .tileCount = 0,
        .firstLayer = static_cast<std::uint32_t>(history.layers.size()),
        .layerCount = static_cast<std::uint32_t>(layers.size()),
        .firstOrder = static_cast<std::uint32_t>(history.orders.size()),
        .orderBeforeCount = static_cast<std::uint32_t>(orderBefore.size()),
        .orderAfterCount = orderBefore.empty() ? 0 : static_cast<std::uint32_t>(canvas.layersOrder.size()),
    });
    history.layers.insert(history.layers.end(), layers.begin(), layers.end());
    if (!orderBefore.empty()) {
        history.orders.insert(history.orders.end(), orderBefore.begin(), orderBefore.end());
        history.orders.insert(history.orders.end(), canvas.layersOrder.begin(), canvas.layersOrder.end());
    }
    ++history.current;
    // After the push: the layers this op deleted are named by it.
    HistoryLayersPurge(canvas);
}

void HistoryUpdate(Canvas canvas) noexcept {
    HistorySpillPoll();
    CanvasState& state = gAppState.canvases[canvas];
    HistoryState& history = state.history;
    HistoryPoolState& pool = gAppState.historyPool;
    if (history.pending == 0 || gAppState.stroke.canvas == canvas || !pool.ops.empty()
        || state.merge.result != kLayerInvalid) {
        return;
    }
    ZoneScopedN("HistoryUpdate");
    const bool undo = history.pending < 0;
    const std::size_t recordIndex = undo ? history.current - 1 : history.current;
    if (recordIndex >= history.records.size()) {
        history.pending = 0;
        return;
    }
    const HistoryRecord record = history.records[recordIndex];
    if (record.layerCount != 0 || record.orderBeforeCount != 0) {
        HistoryLayersApply(state, record, undo);
        history.current = undo ? history.current - 1 : history.current + 1;
        state.modified =
            history.savedCurrent < 0 || static_cast<std::int32_t>(history.current) != history.savedCurrent;
        history.pending += undo ? 1 : -1;
        history.pendingFrame = gAppState.frame;
        return;
    }
    const std::span<HistoryBlock> blocks(history.blocks.data() + record.firstBlock, record.blockCount);
    const std::span<HistoryTile> tiles(history.tiles.data() + record.firstTile, record.tileCount);

    // An upload placed but not recorded yet would land after the swap. A tile deleted for being empty comes back clear
    // for its blocks; its clear copy is recorded after the ops of the same submit, so the swap waits for the next one.
    bool ready = true;
    const auto want = [&](TileKey key, bool recreate) {
        const auto found = state.tileIndices.find(key);
        if (found == state.tileIndices.end()) {
            if (recreate) {
                const Tile tile{
                    .canvas = canvas,
                    .mip = 0,
                    .layer = static_cast<Layer>(key >> kTileLayerBitOffset),
                    .gridPos = TileKeyGridPos(key),
                };
                ready = false;
                if (!TileNew(tile)) {
                    MIDORI_LOG_WARN("history: tile {:#018x} not created again", key);
                }
            }
            return;
        }
        TileState& tile = state.tiles[found->second];
        tile.visibleFrame = gAppState.frame;
        TileAtlasCellMarkVisible(tile.cell);
        ready = ready && HasAnyFlag(tile.flags, TileFlags::Loaded) && !HasAnyFlag(tile.transfer, TileTransfer::Load);
    };
    for (const HistoryBlock& block : blocks) {
        want(block.key, true);
    }
    for (const HistoryTile& tile : tiles) {
        want(tile.key, false);
    }
    if (!ready) {
        if (gAppState.frame - history.pendingFrame >= kHistoryWaitUpdates) {
            MIDORI_LOG_WARN("history: tiles not streamed in after {} updates, {} steps dropped", kHistoryWaitUpdates,
                            history.pending);
            history.pending = 0;
        }
        return;
    }

    // Inserting and deleting move tiles around, so no TileState reference outlives its iteration.
    for (HistoryTile& entry : tiles) {
        const auto found = state.tileIndices.find(entry.key);
        const bool exists = found != state.tileIndices.end();
        if (!exists && entry.cell == kTileAtlasCellInvalid) {
            continue;
        }
        if (!exists) {
            TileState& tile = TileInsert(state, entry.key, std::exchange(entry.cell, kTileAtlasCellInvalid));
            tile.flags |= TileFlags::Loaded | TileFlags::Editable;
            TileAtlasCellSyncPinned(tile);
            TileAtlasCellOwn(tile.cell, canvas, tile.key);
            // Deleted from the file at the next save no more; the save writes it instead.
            std::erase(state.tileDeletes, entry.key);
            LayerCompositesTouch(state, entry.key);
            continue;
        }
        if (entry.cell == kTileAtlasCellInvalid) {
            // TileDelete frees only a cell the tile still holds.
            entry.cell = std::exchange(state.tiles[found->second].cell, kTileAtlasCellInvalid);
            TileAtlasCellOwn(entry.cell, kCanvasInvalid, entry.key);
            const Tile tile{
                .canvas = canvas,
                .mip = 0,
                .layer = static_cast<Layer>(entry.key >> kTileLayerBitOffset),
                .gridPos = TileKeyGridPos(entry.key),
            };
            if (!TileDelete(tile)) {
                MIDORI_LOG_WARN("history: tile {:#018x} not deleted", entry.key);
            }
        } else {
            // Both exist: swap cells (e.g. kSelectionCellSolid <-> real R8 slice).
            TileState& tile = state.tiles[found->second];
            std::swap(entry.cell, tile.cell);
            TileAtlasCellOwn(entry.cell, kCanvasInvalid, entry.key);
            TileAtlasCellOwn(tile.cell, canvas, entry.key);
            tile.flags = (tile.flags | TileFlags::Loaded | TileFlags::Editable | TileFlags::Modified)
                       & ~TileFlags::CachedDisk;
            TileAtlasCellSyncPinned(tile);
            ++tile.edits;
            LayerCompositesTouch(state, entry.key);
        }
    }
    // Restore or stream-swap Disk (QOI) records after all destination tiles are resident.
    if (record.diskBytes > 0 && record.blockCount > pool.slotCapacity) {
        if (!HistorySwapOversizedDiskRecord(state, history.records[recordIndex], blocks)) {
            MIDORI_LOG_WARN("history: failed to swap oversized disk record {}; pending steps dropped", record.sequence);
            history.pending = 0;
            return;
        }
    } else {
        if (record.diskBytes > 0) {
            if (!HistoryRestoreRecord(state, history.records[recordIndex])) {
                MIDORI_LOG_WARN("history: failed to restore spilled record {}; pending steps dropped",
                                record.sequence);
                history.pending = 0;
                return;
            }
        }
        // A tile's blocks are contiguous.
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            auto found = state.tileIndices.find(blocks[i].key);
            if (found == state.tileIndices.end()) {
                // A tile deleted after becoming empty (e.g. SelectionClear) is recreated before swapping its blocks back.
                const bool isSel = TileKeyLayer(blocks[i].key) == state.selection && TileKeyMip(blocks[i].key) == 0;
                const TileAtlasCell cell = isSel ? SelectionAtlasCellTake(canvas, blocks[i].key, true)
                                                 : TileAtlasCellTake(0, canvas, blocks[i].key, true);
                if (cell == kTileAtlasCellInvalid) {
                    continue;
                }
                TileState& recreated = TileInsert(state, blocks[i].key, cell);
                recreated.flags |= TileFlags::Loaded | TileFlags::Editable;
                TileAtlasCellSyncPinned(recreated);
                std::erase(state.tileDeletes, blocks[i].key);
                found = state.tileIndices.find(blocks[i].key);
            }
            TileState& tile = state.tiles[found->second];
            pool.ops.push_back(
                HistoryOp{.slot = blocks[i].slot, .cell = tile.cell, .block = blocks[i].block, .swap = true});
            if (i + 1 < blocks.size() && blocks[i + 1].key == blocks[i].key) {
                continue;
            }
            tile.flags = (tile.flags | TileFlags::Modified) & ~TileFlags::CachedDisk;
            TileAtlasCellSyncPinned(tile);
            ++tile.edits;
            std::erase(state.mipBuilds, blocks[i].key);
            TileMipsDelete(canvas, blocks[i].key);
            LayerCompositesTouch(state, blocks[i].key);
        }
        std::ranges::sort(pool.ops, {}, &HistoryOp::cell);
    }
    if (record.selection) {
        state.selectionBounds = undo ? record.selectionBefore : record.selectionAfter;
    }
    history.current = undo ? history.current - 1 : history.current + 1;
    state.modified = history.savedCurrent < 0 || static_cast<std::int32_t>(history.current) != history.savedCurrent;
    history.pending += undo ? 1 : -1;
    history.pendingFrame = gAppState.frame;
}

void HistoryBudgetApply() noexcept {
    ZoneScopedN("HistoryBudgetApply");
    HistoryPoolState& pool = gAppState.historyPool;
    std::uint32_t vramMb = std::clamp(gAppState.historyVramBudgetMb, kHistoryVramBudgetMinMb, kHistoryVramBudgetMaxMb);
    if (gAppState.gpuVramMb >= kHistoryVramBudgetMinMb) {
        vramMb = std::min(vramMb, std::max(kHistoryVramBudgetMinMb, gAppState.gpuVramMb / 2u));
    }
    gAppState.historyVramBudgetMb = vramMb;
    gAppState.historyDiskBudgetMb =
        std::clamp(gAppState.historyDiskBudgetMb, kHistoryDiskBudgetMinMb, kHistoryDiskBudgetMaxMb);
    const std::uint32_t targetSlots = vramMb * kHistorySlotsPerMb;

    if (pool.slotCapacity == 0) {
        if (!GraphicsHistoryResize(targetSlots)) {
            return;
        }
        pool.slotCapacity = targetSlots;
        pool.freeSlots.clear();
        pool.freeSlots.reserve(targetSlots);
        // Largest first, so pop_back gives the smallest.
        for (std::uint32_t slot = targetSlots; slot > 0; --slot) {
            pool.freeSlots.push_back(slot - 1);
        }
        return;
    }

    if (targetSlots > pool.slotCapacity) {
        const std::uint32_t oldCap = pool.slotCapacity;
        if (!GraphicsHistoryResize(targetSlots)) {
            return;
        }
        pool.slotCapacity = targetSlots;
        pool.freeSlots.reserve(pool.freeSlots.size() + (targetSlots - oldCap));
        for (std::uint32_t slot = targetSlots; slot > oldCap; --slot) {
            pool.freeSlots.push_back(slot - 1);
        }
    } else if (targetSlots < pool.slotCapacity) {
        // Spill (or drop if disk budget is 0) oldest VRAM records until all live VRAM blocks fit inside targetSlots,
        // and relocate any remaining live blocks whose slot index >= targetSlots into free slots < targetSlots.
        const auto vramUsedSlots = [&]() -> std::uint32_t {
            return pool.slotCapacity >= pool.freeSlots.size()
                     ? pool.slotCapacity - static_cast<std::uint32_t>(pool.freeSlots.size())
                     : 0u;
        };
        while (vramUsedSlots() > targetSlots) {
            if (gAppState.historyDiskBudgetMb > 0 && HistorySpillOldest()) {
                continue;
            }
            if (!HistoryDropOldest()) {
                break;
            }
        }
        // Build occupancy bitmap for [0, targetSlots) and collect any live blocks sitting at slot >= targetSlots.
        std::vector<std::uint8_t> used(targetSlots, 0);
        std::vector<HistoryBlock*> highBlocks;
        for (CanvasState& canvas : gAppState.canvases) {
            if (canvas.id == kCanvasInvalid) {
                continue;
            }
            for (const HistoryRecord& rec : canvas.history.records) {
                if (rec.diskBytes != 0) {
                    continue;
                }
                for (std::uint32_t i = rec.firstBlock; i < rec.firstBlock + rec.blockCount; ++i) {
                    HistoryBlock& blk = canvas.history.blocks[i];
                    if (blk.slot == kHistorySlotInvalid) {
                        continue;
                    }
                    if (blk.slot < targetSlots) {
                        used[blk.slot] = 1;
                    } else {
                        highBlocks.push_back(&blk);
                    }
                }
            }
        }
        if (!highBlocks.empty()) {
            std::vector<std::uint32_t> srcSlots(highBlocks.size());
            std::vector<std::uint32_t> dstSlots;
            dstSlots.reserve(highBlocks.size());
            for (std::size_t i = 0; i < highBlocks.size(); ++i) {
                srcSlots[i] = highBlocks[i]->slot;
            }
            for (std::uint32_t s = 0; s < targetSlots && dstSlots.size() < highBlocks.size(); ++s) {
                if (!used[s]) {
                    dstSlots.push_back(s);
                    used[s] = 1;
                }
            }
            std::vector<std::byte> pixels(highBlocks.size() * kHistoryBlockBytes);
            if (dstSlots.size() == highBlocks.size() && GraphicsHistoryDownload(srcSlots, pixels)
                && GraphicsHistoryUpload(dstSlots, pixels)) {
                for (std::size_t i = 0; i < highBlocks.size(); ++i) {
                    highBlocks[i]->slot = dstSlots[i];
                }
            }
        }
        if (GraphicsHistoryResize(targetSlots)) {
            pool.slotCapacity = targetSlots;
            pool.freeSlots.clear();
            pool.freeSlots.reserve(targetSlots);
            for (std::uint32_t s = targetSlots; s > 0; --s) {
                if (!used[s - 1]) {
                    pool.freeSlots.push_back(s - 1);
                }
            }
        }
    }
    HistoryEnforceDiskBudget();
}

void HistoryCanvasClear(CanvasState& canvas) noexcept {
    HistoryRecordsFree(canvas.history, 0, canvas.history.records.size());
}

void HistoryPoolShutdown() noexcept {
    HistoryPoolState& pool = gAppState.historyPool;
    if (pool.spill.encodeThread.joinable()) {
        pool.spill.encodeThread.join();
    }
    pool.spill.stage = HistorySpillStage::Idle;
    pool.spill.slots.clear();
    pool.spill.rawPixels.clear();
    pool.spill.blob.clear();
    if (pool.diskCache.env) {
        const std::filesystem::path path = HistoryEnvPath(pool.diskCache.env);
        std::filesystem::path lock = path;
        lock += MDBX_LOCK_SUFFIX;
        mdbx_env_close(pool.diskCache.env);
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(lock, ec);
    }
    pool.diskCache = {};
    pool.diskQoiBytes = 0;
}

} // namespace Midori
