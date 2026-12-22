#include "midori/canvas.hpp"

#include "midori/app.hpp"
#include "midori/graphics.hpp"
#include "midori/job.hpp"
#include "midori/layer.hpp"
#include "midori/log.hpp"
#include "midori/tag.hpp"
#include "midori/tile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <emmintrin.h>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <mdbx.h>
#include <qoi.h>
#include <tracy/Tracy.hpp>

namespace Midori {

namespace {

constexpr const char* kMetaTable = "meta";
constexpr const char* kLayersTable = "layers";
constexpr const char* kTilesTable = "tiles";
// Large growth steps keep remapping rare; the cap only bounds the address space reserved for the map.
// 16 KiB pages reduce overflow chains for QOI tiles (~8-25 KiB) without heavy write amplification on small saves.
constexpr intptr_t kFileGrowth = intptr_t{64} << 20;
constexpr intptr_t kFileSizeMax = intptr_t{1} << 40;
constexpr intptr_t kFilePageSize = 16384;

void LogMdbx(const char* what, int rc) noexcept {
    MIDORI_LOG_ERROR("{} failed: {}", what, mdbx_strerror(rc));
}

template<typename T>
[[nodiscard]] MDBX_val Val(const T& value) noexcept {
    return MDBX_val{.iov_base = const_cast<T*>(&value), .iov_len = sizeof(T)};
}

[[nodiscard]] std::filesystem::path LockPath(const std::filesystem::path& path) noexcept {
    std::filesystem::path lock = path;
    lock += MDBX_LOCK_SUFFIX;
    return lock;
}

// On Windows libmdbx reads a narrow path in the thread's ANSI code page, which the manifest's UTF-8 does not change, so
// paths go through its wide calls there. Elsewhere the native path is already UTF-8.
[[nodiscard]] int EnvOpen(MDBX_env* env, const std::filesystem::path& path, MDBX_env_flags_t flags,
                          mdbx_mode_t mode) noexcept {
#if defined(_WIN32)
    return mdbx_env_openW(env, path.c_str(), flags, mode);
#else
    return mdbx_env_open(env, path.c_str(), flags, mode);
#endif
}

// Empty when libmdbx has none.
[[nodiscard]] std::filesystem::path EnvPath(const MDBX_env* env) noexcept {
#if defined(_WIN32)
    const wchar_t* path = nullptr;
    return mdbx_env_get_pathW(env, &path) == MDBX_SUCCESS ? std::filesystem::path(path) : std::filesystem::path();
#else
    const char* path = nullptr;
    return mdbx_env_get_path(env, &path) == MDBX_SUCCESS ? std::filesystem::path(path) : std::filesystem::path();
#endif
}

// libmdbx keeps the lock file even in exclusive mode; nothing else can be using it once the env is closed.
void CanvasFileClose(CanvasFile& file) noexcept {
    ZoneScopedN("CanvasFileClose");
    if (file.env) {
        const std::filesystem::path path = EnvPath(file.env);
        const std::filesystem::path lock = path.empty() ? path : LockPath(path);
        mdbx_env_close(file.env);
        std::error_code ec;
        std::filesystem::remove(lock, ec);
    }
    file = {};
}

// Exclusive: another process cannot open the file while it is ours.
[[nodiscard]] Result<CanvasFile> CanvasFileOpen(const std::filesystem::path& path, bool create, Error error,
                                                MDBX_env_flags_t envFlags) noexcept {
    ZoneScopedN("CanvasFileOpen");
    CanvasFile file{};
    const auto fail = [&file, error](const char* what, int rc) {
        LogMdbx(what, rc);
        CanvasFileClose(file);
        return std::unexpected(error);
    };
    if (const int rc = mdbx_env_create(&file.env); rc != MDBX_SUCCESS) {
        file.env = nullptr;
        return fail("mdbx_env_create", rc);
    }
    if (const int rc = mdbx_env_set_maxdbs(file.env, 3); rc != MDBX_SUCCESS) {
        return fail("mdbx_env_set_maxdbs", rc);
    }
    if (const int rc = mdbx_env_set_geometry(file.env, -1, -1, kFileSizeMax, kFileGrowth, -1, kFilePageSize);
        rc != MDBX_SUCCESS) {
        return fail("mdbx_env_set_geometry", rc);
    }
    // Mode 0 opens an existing file only.
    if (const int rc = EnvOpen(file.env, path, MDBX_NOSUBDIR | MDBX_EXCLUSIVE | envFlags,
                               static_cast<mdbx_mode_t>(create ? 0644 : 0));
        rc != MDBX_SUCCESS) {
        return fail("mdbx_env_open", rc);
    }

    MDBX_txn* txn = nullptr;
    if (const int rc = mdbx_txn_begin(file.env, nullptr, MDBX_TXN_READWRITE, &txn); rc != MDBX_SUCCESS) {
        return fail("mdbx_txn_begin", rc);
    }
    const MDBX_db_flags_t flags = create ? MDBX_INTEGERKEY | MDBX_CREATE : MDBX_INTEGERKEY;
    for (const auto& [name, dbi] : {std::pair{kMetaTable, &file.metaDbi}, std::pair{kLayersTable, &file.layersDbi},
                                    std::pair{kTilesTable, &file.tilesDbi}}) {
        if (const int rc = mdbx_dbi_open(txn, name, flags, dbi); rc != MDBX_SUCCESS) {
            mdbx_txn_abort(txn);
            return fail("mdbx_dbi_open", rc);
        }
    }
    if (const int rc = mdbx_txn_commit(txn); rc != MDBX_SUCCESS) {
        return fail("mdbx_txn_commit", rc);
    }
    return file;
}

// A cache is named <kCachePrefix><ticks>-<canvas><kCacheExtension>, its lock file that with MDBX_LOCK_SUFFIX after.
constexpr std::string_view kCachePrefix = "midori-";
constexpr std::string_view kCacheExtension = ".cache";

// A new file in the temp directory. Losing it in a crash loses nothing saved, so it is never synced.
[[nodiscard]] CanvasFile CacheOpen(Canvas canvas) noexcept {
    ZoneScopedN("CacheOpen");
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (!ec) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::array<char, 64> name{};
        std::format_to_n(name.data(), name.size() - 1, "{}{}-{}{}", kCachePrefix, stamp, canvas, kCacheExtension);
        const auto cache = CanvasFileOpen(dir / name.data(), true, Error::TileCacheFailed, MDBX_UTTERLY_NOSYNC);
        if (cache) {
            return *cache;
        }
    }
    MIDORI_LOG_WARN("canvas {}: no tile cache, unsaved tiles keep their atlas cells", canvas);
    return {};
}

void CacheClose(CanvasFile& cache) noexcept {
    ZoneScopedN("CacheClose");
    const std::filesystem::path path = cache.env ? EnvPath(cache.env) : std::filesystem::path();
    CanvasFileClose(cache);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

void CacheLeftoversRemove() noexcept {
    ZoneScopedN("CacheLeftoversRemove");
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return;
    }
    const std::string lockSuffix = PathUtf8(LockPath(kCacheExtension));
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string utf8 = PathUtf8(it->path().filename());
        if (!utf8.starts_with(kCachePrefix) || (!utf8.ends_with(kCacheExtension) && !utf8.ends_with(lockSuffix))) {
            continue;
        }
        // One in use, by another running Midori, refuses to go.
        std::error_code removed;
        if (std::filesystem::remove(it->path(), removed)) {
            MIDORI_LOG_INFO("removed the leftover tile cache {}", utf8);
        }
    }
}

namespace {

// Every texel transparent: premultiplied, so every byte is zero. Only level-0 tiles are removed for it; an empty
// level 1-3 tile of a painted one would only be built again.
[[nodiscard]] bool TileEmpty(PixelFormat format, const std::byte* pixels) noexcept {
    const std::size_t totalBytes = TileBytes(format);
    const auto* p = reinterpret_cast<const char*>(pixels);
    const __m128i zero = _mm_setzero_si128();
    // 64 bytes (1 cache line) per iteration using SSE2 (guaranteed on x64).
    std::size_t i = 0;
    for (; i + 64 <= totalBytes; i += 64) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 16));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 32));
        const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 48));
        const __m128i acc = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(acc, zero)) != 0xFFFF) {
            return false;
        }
    }
    for (; i < totalBytes; ++i) {
        if (p[i] != 0) {
            return false;
        }
    }
    return true;
}

constexpr std::array<std::uint8_t, 4> kR8RleMagic = {'M', 'R', '8', '1'};

// A tile of `level` laid out as TileLevelBytes in `pixels`. RGBA8 is a QOI stream in this thread's QOI buffer;
// R8 (selection masks) uses a compact (count-1, value) RLE stream with fallback to raw if incompressible.
[[nodiscard]] const void* TileEncode(TileMip level, PixelFormat format, const std::byte* pixels, int& size) noexcept {
    ZoneScopedN("TileEncode");
    if (format == PixelFormat::R8) {
        const std::size_t rawBytes = TileLevelBytes(level, format);
        const auto* src = reinterpret_cast<const std::uint8_t*>(pixels);
        thread_local std::vector<std::uint8_t> rleBuf;
        rleBuf.clear();
        rleBuf.reserve(4 + (rawBytes / 4));
        rleBuf.insert(rleBuf.end(), kR8RleMagic.begin(), kR8RleMagic.end());
        std::size_t i = 0;
        while (i < rawBytes) {
            const std::uint8_t val = src[i];
            std::size_t run = 1;
            const std::size_t maxRun = std::min<std::size_t>(256, rawBytes - i);
            while (run < maxRun && src[i + run] == val) {
                ++run;
            }
            if (rleBuf.size() + 2 >= rawBytes) {
                size = static_cast<int>(rawBytes);
                return pixels;
            }
            rleBuf.push_back(static_cast<std::uint8_t>(run - 1));
            rleBuf.push_back(val);
            i += run;
        }
        size = static_cast<int>(rleBuf.size());
        return rleBuf.data();
    }
    if (format != PixelFormat::RGBA8) {
        size = static_cast<int>(TileLevelBytes(level, format));
        return pixels;
    }
    const std::uint32_t side = TileLevelSize(level);
    const std::size_t row = std::size_t{side} * 4llu;
    // Only rows narrower than the 256-byte pitch are padded: level 3, 32^2.
    std::array<std::byte, 32llu * 32llu * 4llu> packed;
    if (TileLevelPitch(level, format) != row) {
        MIDORI_ASSERT(row * side <= packed.size(), "level {} padded", level);
        for (std::uint32_t y = 0; y < side; ++y) {
            std::memcpy(packed.data() + (y * row), pixels + (y * TileLevelPitch(level, format)), row);
        }
        pixels = packed.data();
    }
    const qoi_desc desc{.width = side, .height = side, .channels = 4, .colorspace = QOI_LINEAR};
    return qoi_encode(pixels, &desc, &size);
}

// Into TileLevelBytes of `pixels`. Version 1 files hold RGBA8 tiles raw: QOI's magic "qoif" read as a premultiplied
// texel has more red than alpha, so no raw tile starts with it.
[[nodiscard]] bool TileDecode(TileMip level, PixelFormat format, const MDBX_val& value, std::byte* pixels) noexcept {
    ZoneScopedN("TileDecode");
    const auto* data = static_cast<const unsigned char*>(value.iov_base);
    if (format == PixelFormat::R8) {
        const std::size_t expected = TileLevelBytes(level, format);
        if (value.iov_len >= 4 && std::memcmp(data, kR8RleMagic.data(), 4) == 0) {
            if (((value.iov_len - 4) & 1u) != 0) {
                return false;
            }
            std::size_t out = 0;
            for (std::size_t i = 4; i < value.iov_len; i += 2) {
                const std::size_t run = std::size_t{data[i]} + 1u;
                if (out + run > expected) {
                    return false;
                }
                std::memset(pixels + out, data[i + 1], run);
                out += run;
            }
            return out == expected;
        }
        if (value.iov_len != expected) {
            return false;
        }
        std::memcpy(pixels, data, value.iov_len);
        return true;
    }
    if (format != PixelFormat::RGBA8) {
        if (value.iov_len != TileLevelBytes(level, format)) {
            return false;
        }
        std::memcpy(pixels, data, value.iov_len);
        return true;
    }
    if (value.iov_len == TileLevelBytes(level, format) && std::memcmp(data, "qoif", 4) != 0) {
        std::memcpy(pixels, data, value.iov_len);
        return true;
    }
    // The header's size is checked first, so a broken stream never asks for a large allocation.
    const std::uint32_t side = TileLevelSize(level);
    const auto bigEndian = [data](std::size_t offset) {
        return (std::uint32_t{data[offset]} << 24) | (std::uint32_t{data[offset + 1]} << 16)
             | (std::uint32_t{data[offset + 2]} << 8) | std::uint32_t{data[offset + 3]};
    };
    if (value.iov_len < 12 || bigEndian(4) != side || bigEndian(8) != side) {
        return false;
    }
    qoi_desc desc{};
    void* decoded = qoi_decode(data, static_cast<int>(value.iov_len), &desc, 4);
    if (!decoded) {
        return false;
    }
    const std::size_t row = std::size_t{side} * 4;
    const std::size_t pitch = TileLevelPitch(level, format);
    if (pitch == row) {
        // Contiguous levels (mip 0..2): one streaming copy into the upload buffer instead of 256 row copies.
        std::memcpy(pixels, decoded, row * side);
    } else {
        for (std::uint32_t y = 0; y < side; ++y) {
            std::memcpy(pixels + (y * pitch), static_cast<const std::byte*>(decoded) + (y * row), row);
        }
    }
    return true;
}

// Per-canvas byte counters for the temporary QOI mmap cache (exact across overwrites; zero extra maps or mutexes).
std::array<std::atomic<std::uint64_t>, kCanvasMax> gCacheQoiBytes{};

[[nodiscard]] std::uint64_t CacheQoiBytesTotal() noexcept {
    std::uint64_t total = 0;
    for (const auto& bytes : gCacheQoiBytes) {
        total += bytes.load(std::memory_order_relaxed);
    }
    return total;
}

// A TileBytes stride per key in `pixels`, each tile TileLevelBytes of its level.
[[nodiscard]] Result<void> TilesRead(const CanvasFile& file, PixelFormat format, std::span<const TileKey> keys,
                                     std::span<std::byte> pixels) noexcept {
    ZoneScopedN("TilesRead");
    MIDORI_ASSERT(pixels.size() == keys.size() * TileBytes(format), "{} bytes for {} tiles", pixels.size(),
                  keys.size());
    if (keys.empty()) {
        return {};
    }
    MDBX_txn* txn = nullptr;
    if (const int rc = mdbx_txn_begin(file.env, nullptr, MDBX_TXN_RDONLY, &txn); rc != MDBX_SUCCESS) {
        LogMdbx("mdbx_txn_begin", rc);
        return std::unexpected(Error::TileReadFailed);
    }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        MDBX_val key = Val(keys[i]);
        MDBX_val value{};
        const int rc = mdbx_get(txn, file.tilesDbi, &key, &value);
        if (rc != MDBX_SUCCESS
            || !TileDecode(TileKeyMip(keys[i]), format, value, pixels.data() + (i * TileBytes(format)))) {
            MIDORI_LOG_ERROR("reading tile {:#018x}: {}", keys[i],
                             rc == MDBX_SUCCESS ? "invalid data" : mdbx_strerror(rc));
            mdbx_txn_abort(txn);
            return std::unexpected(Error::TileReadFailed);
        }
    }
    mdbx_txn_abort(txn);
    return {};
}

[[nodiscard]] Result<void> TilesWrite(const CanvasFile& file, PixelFormat format, std::span<const TileKey> keys,
                                      std::span<const std::byte> pixels,
                                      Canvas cacheCanvas = kCanvasInvalid) noexcept {
    ZoneScopedN("TilesWrite");
    MIDORI_ASSERT(pixels.size() == keys.size() * TileBytes(format), "{} bytes for {} tiles", pixels.size(),
                  keys.size());
    MDBX_txn* txn = nullptr;
    if (const int rc = mdbx_txn_begin(file.env, nullptr, MDBX_TXN_READWRITE, &txn); rc != MDBX_SUCCESS) {
        LogMdbx("mdbx_txn_begin", rc);
        return std::unexpected(Error::TileCacheFailed);
    }
    std::int64_t qoiDelta = 0;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        int size = 0;
        const void* encoded = TileEncode(TileKeyMip(keys[i]), format, pixels.data() + (i * TileBytes(format)), size);
        if (!encoded) {
            MIDORI_LOG_ERROR("encoding tile {:#018x} failed", keys[i]);
            mdbx_txn_abort(txn);
            return std::unexpected(Error::TileCacheFailed);
        }
        MDBX_val key = Val(keys[i]);
        if (cacheCanvas != kCanvasInvalid) {
            MDBX_val prev{};
            if (mdbx_get(txn, file.tilesDbi, &key, &prev) == MDBX_SUCCESS) {
                qoiDelta -= static_cast<std::int64_t>(prev.iov_len);
            }
        }
        MDBX_val value{.iov_base = const_cast<void*>(encoded), .iov_len = static_cast<std::size_t>(size)};
        const int rc = mdbx_put(txn, file.tilesDbi, &key, &value, MDBX_UPSERT);
        if (rc != MDBX_SUCCESS) {
            LogMdbx("mdbx_put tile", rc);
            mdbx_txn_abort(txn);
            return std::unexpected(Error::TileCacheFailed);
        }
        if (cacheCanvas != kCanvasInvalid) {
            qoiDelta += size;
        }
    }
    if (const int rc = mdbx_txn_commit(txn); rc != MDBX_SUCCESS) {
        LogMdbx("mdbx_txn_commit", rc);
        return std::unexpected(Error::TileCacheFailed);
    }
    if (cacheCanvas != kCanvasInvalid) {
        if (qoiDelta >= 0) {
            gCacheQoiBytes[cacheCanvas].fetch_add(static_cast<std::uint64_t>(qoiDelta), std::memory_order_relaxed);
        } else {
            gCacheQoiBytes[cacheCanvas].fetch_sub(static_cast<std::uint64_t>(-qoiDelta), std::memory_order_relaxed);
        }
    }
    return {};
}

// Writes what changed since the last save, or the whole canvas into a new file when `all`. Deletes go
// first, so a tile deleted then created again is written. Transparent level-0 tiles are not written but deleted from
// the file with their level 1-3 tiles, and returned in `empties`, sorted, for the caller to delete once committed.
[[nodiscard]] Result<void> CanvasFileWrite(CanvasState& canvas, const CanvasFile& file, bool all,
                                           std::vector<TileKey>& empties) noexcept {
    ZoneScopedN("CanvasFileWrite");
    // Tiles in the atlas are downloaded. Evicted ones are read from the cache, or from the canvas's own file when
    // unchanged since its last save.
    std::vector<TileAtlasCell> cells;
    std::vector<TileKey> keys; // the atlas ones, then the cached ones, then the saved ones
    std::vector<TileKey> cachedKeys;
    std::vector<TileKey> savedKeys;
    for (const TileState& tile : canvas.tiles) {
        // The selection is not saved.
        if ((!all && !HasAnyFlag(tile.flags, TileFlags::Modified)) || HasAnyFlag(tile.flags, TileFlags::Composite)
            || HasAnyFlag(canvas.layers[TileKeyLayer(tile.key)].flags, LayerFlags::Mask)) {
            continue;
        }
        if (tile.cell != kTileAtlasCellInvalid) {
            cells.push_back(tile.cell);
            keys.push_back(tile.key);
        } else if (HasAnyFlag(tile.flags, TileFlags::CachedDisk)) {
            cachedKeys.push_back(tile.key);
        } else {
            savedKeys.push_back(tile.key);
        }
    }
    MIDORI_ASSERT(all || savedKeys.empty(), "modified tiles evicted without a cache");
    const std::size_t tileBytes = TileBytes(canvas.pixelFormat);
    std::vector<std::byte> pixels((keys.size() + cachedKeys.size() + savedKeys.size()) * tileBytes);
    const std::span<std::byte> downloaded = std::span(pixels).first(cells.size() * tileBytes);
    const std::span<std::byte> cached = std::span(pixels).subspan(downloaded.size(), cachedKeys.size() * tileBytes);
    const std::span<std::byte> saved = std::span(pixels).subspan(downloaded.size() + cached.size());
    if (const auto res = GraphicsTilesDownload(cells, downloaded); !res) {
        return std::unexpected(res.error());
    }
    if (!TilesRead(canvas.cache, canvas.pixelFormat, cachedKeys, cached)
        || !TilesRead(canvas.file, canvas.pixelFormat, savedKeys, saved)) {
        return std::unexpected(Error::CanvasSaveFailed);
    }
    keys.insert(keys.end(), cachedKeys.begin(), cachedKeys.end());
    keys.insert(keys.end(), savedKeys.begin(), savedKeys.end());

    MDBX_txn* txn = nullptr;
    if (const int rc = mdbx_txn_begin(file.env, nullptr, MDBX_TXN_READWRITE, &txn); rc != MDBX_SUCCESS) {
        LogMdbx("mdbx_txn_begin", rc);
        return std::unexpected(Error::CanvasSaveFailed);
    }
    const auto fail = [txn](const char* what, int rc) {
        LogMdbx(what, rc);
        mdbx_txn_abort(txn);
        return std::unexpected(Error::CanvasSaveFailed);
    };
    const auto put = [txn](MDBX_dbi dbi, MDBX_val key, MDBX_val value) {
        return mdbx_put(txn, dbi, &key, &value, MDBX_UPSERT);
    };

    if (!all) {
        for (Layer id = 0; id < canvas.largestLayer; ++id) {
            if (!HasAnyFlag(canvas.layers[id].flags, LayerFlags::Purged)) {
                continue;
            }
            const std::uint32_t layerKey = id;
            MDBX_val key = Val(layerKey);
            if (const int rc = mdbx_del(txn, file.layersDbi, &key, nullptr);
                rc != MDBX_SUCCESS && rc != MDBX_NOTFOUND) {
                return fail("mdbx_del", rc);
            }
            MDBX_cursor* cursor = nullptr;
            if (const int rc = mdbx_cursor_open(txn, file.tilesDbi, &cursor); rc != MDBX_SUCCESS) {
                return fail("mdbx_cursor_open", rc);
            }
            const TileKey first = TileKey{id} << kTileLayerBitOffset;
            int rc = MDBX_SUCCESS;
            for (;;) {
                MDBX_val found = Val(first);
                MDBX_val value{};
                rc = mdbx_cursor_get(cursor, &found, &value, MDBX_SET_RANGE);
                if (rc != MDBX_SUCCESS) {
                    break;
                }
                TileKey foundKey{};
                std::memcpy(&foundKey, found.iov_base, sizeof(foundKey));
                if ((foundKey >> kTileLayerBitOffset) != id) {
                    rc = MDBX_NOTFOUND;
                    break;
                }
                rc = mdbx_cursor_del(cursor, MDBX_CURRENT);
                if (rc != MDBX_SUCCESS) {
                    break;
                }
            }
            mdbx_cursor_close(cursor);
            if (rc != MDBX_NOTFOUND) {
                return fail("deleting layer tiles", rc);
            }
        }
        for (const TileKey tileKey : canvas.tileDeletes) {
            MDBX_val key = Val(tileKey);
            if (const int rc = mdbx_del(txn, file.tilesDbi, &key, nullptr); rc != MDBX_SUCCESS && rc != MDBX_NOTFOUND) {
                return fail("mdbx_del", rc);
            }
        }
    }

    const CanvasFileHeader header{
        .magic = kCanvasFileMagic,
        .version = kCanvasFileVersion,
        .largestLayer = canvas.largestLayer,
        .pixelFormat = canvas.pixelFormat,
        .reserved = 0,
    };
    const auto headerKey = std::to_underlying(CanvasFileMeta::Header);
    if (const int rc = put(file.metaDbi, Val(headerKey), Val(header)); rc != MDBX_SUCCESS) {
        return fail("mdbx_put header", rc);
    }
    const auto orderKey = std::to_underlying(CanvasFileMeta::LayersOrder);
    const MDBX_val order{.iov_base = canvas.layersOrder.data(), .iov_len = canvas.layersOrder.size() * sizeof(Layer)};
    if (const int rc = put(file.metaDbi, Val(orderKey), order); rc != MDBX_SUCCESS) {
        return fail("mdbx_put layers order", rc);
    }
    const auto tagNamesKey = std::to_underlying(CanvasFileMeta::TagNames);
    if (const int rc = put(file.metaDbi, Val(tagNamesKey), Val(canvas.tagNames)); rc != MDBX_SUCCESS) {
        return fail("mdbx_put tag names", rc);
    }
    const auto tagTilesKey = std::to_underlying(CanvasFileMeta::TagTiles);
    const MDBX_val tagTiles{.iov_base = canvas.tagTiles.data(), .iov_len = canvas.tagTiles.size() * sizeof(TagTile)};
    if (const int rc = put(file.metaDbi, Val(tagTilesKey), tagTiles); rc != MDBX_SUCCESS) {
        return fail("mdbx_put tag tiles", rc);
    }
    const auto tagHuesKey = std::to_underlying(CanvasFileMeta::TagHues);
    if (const int rc = put(file.metaDbi, Val(tagHuesKey), Val(canvas.tagHues)); rc != MDBX_SUCCESS) {
        return fail("mdbx_put tag hues", rc);
    }
    const auto exportZonesKey = std::to_underlying(CanvasFileMeta::ExportZones);
    std::vector<std::byte> exportZonesData = ExportZonesSerialize(canvas.exportZones);
    const MDBX_val exportZonesVal{.iov_base = exportZonesData.data(), .iov_len = exportZonesData.size()};
    if (const int rc = put(file.metaDbi, Val(exportZonesKey), exportZonesVal); rc != MDBX_SUCCESS) {
        return fail("mdbx_put export zones", rc);
    }
    const auto rulersKey = std::to_underlying(CanvasFileMeta::Rulers);
    std::vector<std::byte> rulersData = RulersSerialize(canvas.rulers);
    const MDBX_val rulersVal{.iov_base = rulersData.data(), .iov_len = rulersData.size()};
    if (const int rc = put(file.metaDbi, Val(rulersKey), rulersVal); rc != MDBX_SUCCESS) {
        return fail("mdbx_put rulers", rc);
    }

    // The layers in the order, and the Deleted ones history can still bring back, with their tiles.
    for (Layer id = 0; id < canvas.largestLayer; ++id) {
        const LayerState& layer = canvas.layers[id];
        const bool kept =
            canvas.layerHeights[id] != kLayerInvalid
            || (HasAnyFlag(layer.flags, LayerFlags::Deleted) && !HasAnyFlag(layer.flags, LayerFlags::Purged));
        if (!kept || (!all && !HasAnyFlag(layer.flags, LayerFlags::Dirty))) {
            continue;
        }
        const std::uint32_t layerKey = id;
        const LayerFileEntry entry{
            .name = canvas.layerNames[id],
            .opacity = layer.opacity,
            .contentGeneration = layer.contentGeneration,
            .tileCount = layer.tileCount,
            .descendants = layer.descendants,
            .blendMode = layer.blendMode,
            .flags = layer.flags & ~LayerFlags::Dirty,
        };
        if (const int rc = put(file.layersDbi, Val(layerKey), Val(entry)); rc != MDBX_SUCCESS) {
            return fail("mdbx_put layer", rc);
        }
    }

    // A tile in the stroke is written whatever it holds: the stroke keeps painting into its cell.
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (TileKeyMip(keys[i]) == 0 && !StrokeHasTile(gAppState.stroke, canvas.id, keys[i])
            && TileEmpty(canvas.pixelFormat, pixels.data() + (i * tileBytes))) {
            empties.push_back(keys[i]);
        }
    }
    std::ranges::sort(empties);
    for (const TileKey empty : all ? std::span<const TileKey>{} : std::span<const TileKey>(empties)) {
        for (TileMip mip = 0; mip < kTileMipMax; ++mip) {
            MDBX_val key = Val(TileKeyWithMip(empty, mip));
            if (const int rc = mdbx_del(txn, file.tilesDbi, &key, nullptr); rc != MDBX_SUCCESS && rc != MDBX_NOTFOUND) {
                return fail("mdbx_del", rc);
            }
        }
    }

    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (std::ranges::binary_search(empties, TileKeyWithMip(keys[i], 0))) {
            continue;
        }
        int size = 0;
        const void* encoded =
            TileEncode(TileKeyMip(keys[i]), canvas.pixelFormat, pixels.data() + (i * tileBytes), size);
        if (!encoded) {
            MIDORI_LOG_ERROR("encoding tile {:#018x} failed", keys[i]);
            mdbx_txn_abort(txn);
            return std::unexpected(Error::CanvasSaveFailed);
        }
        const MDBX_val value{.iov_base = const_cast<void*>(encoded), .iov_len = static_cast<std::size_t>(size)};
        const int rc = put(file.tilesDbi, Val(keys[i]), value);
        if (rc != MDBX_SUCCESS) {
            return fail("mdbx_put tile", rc);
        }
    }

    // A failed commit ends the transaction too.
    if (const int rc = mdbx_txn_commit(txn); rc != MDBX_SUCCESS) {
        LogMdbx("mdbx_txn_commit", rc);
        return std::unexpected(Error::CanvasSaveFailed);
    }
    return {};
}

// After the save committed, so the file no longer holds them either.
void CanvasEmptiesDelete(CanvasState& canvas, std::span<const TileKey> empties) noexcept {
    for (const TileKey key : empties) {
        const Tile tile{
            .canvas = canvas.id,
            .mip = 0,
            .layer = static_cast<Layer>(key >> kTileLayerBitOffset),
            .gridPos = TileKeyGridPos(key),
        };
        if (!TileDelete(tile)) {
            MIDORI_LOG_WARN("empty tile {:#018x} not deleted", key);
        }
    }
}

// The whole canvas into a new file at `temp` then renamed over `path`, so a failure leaves the old file as it was.
[[nodiscard]] Result<void> CanvasFileWriteAside(CanvasState& canvas, const std::filesystem::path& path,
                                                std::vector<TileKey>& empties) noexcept {
    std::error_code ec;
    std::filesystem::path temp = path;
    temp += ".tmp";
    std::filesystem::remove(temp, ec);
    std::filesystem::remove(LockPath(temp), ec);
    auto file = CanvasFileOpen(temp, true, Error::CanvasSaveFailed, MDBX_ENV_DEFAULTS);
    if (!file) {
        return std::unexpected(file.error());
    }
    const auto written = CanvasFileWrite(canvas, *file, true, empties);
    CanvasFileClose(*file);
    if (!written) {
        std::filesystem::remove(temp, ec);
        return written;
    }
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        MIDORI_LOG_ERROR("replacing {} failed: {}", PathUtf8(path), ec.message());
        std::filesystem::remove(temp, ec);
        return std::unexpected(Error::CanvasSaveFailed);
    }
    return {};
}

// Its autosave is no longer needed.
void CanvasMarkSaved(CanvasState& canvas) noexcept {
    ZoneScopedN("CanvasMarkSaved");
    CanvasBackupRemove(canvas.backup);
    canvas.backup.clear();
    for (TileState& tile : canvas.tiles) {
        if (!HasAnyFlag(tile.flags, TileFlags::Composite)
            && !HasAnyFlag(canvas.layers[TileKeyLayer(tile.key)].flags, LayerFlags::Mask)) {
            tile.flags = (tile.flags | TileFlags::Saved) & ~TileFlags::Modified;
            TileAtlasCellSyncPinned(tile);
        }
    }
    canvas.tileDeletes.clear();
    for (Layer id = 0; id < canvas.largestLayer; ++id) {
        canvas.layers[id].flags &= ~LayerFlags::Dirty;
        if (HasAnyFlag(canvas.layers[id].flags, LayerFlags::Purged)) {
            canvas.layers[id] = {};
            canvas.layerNames[id] = {};
            canvas.freeLayers.insert(std::ranges::upper_bound(canvas.freeLayers, id, std::greater{}), id);
        }
    }
    canvas.modified = false;
    canvas.history.savedCurrent = static_cast<std::int32_t>(canvas.history.current);
}

[[nodiscard]] Result<Canvas> CanvasSlotTake() noexcept {
    ZoneScopedN("CanvasSlotTake");
    const auto it = std::ranges::find(gAppState.canvases, kCanvasInvalid, &CanvasState::id);
    if (it == gAppState.canvases.end()) {
        MIDORI_LOG_ERROR("all {} canvases are in use", kCanvasMax);
        return std::unexpected(Error::CanvasLimitReached);
    }
    it->id = static_cast<Canvas>(it - gAppState.canvases.begin());
    it->cache = CacheOpen(it->id);
    return it->id;
}

// Level-0 tiles whose level 1-3 tiles one update queues, to keep each submit's dispatches small.
constexpr std::uint32_t kMipBuildsPerUpdate = 64;
// Grid positions whose composites one update queues, for the same reason.
constexpr std::uint32_t kCompositesPerUpdate = 64;
// Grid positions of a merge one update queues, and how many ahead of them stream their sources in.
constexpr std::uint32_t kMergesPerUpdate = 16;
constexpr std::size_t kMergeWindow = 32;

// Null once the tile was deleted, its slot orphaned or its canvas destroyed.
[[nodiscard]] TileState* TileFind(Canvas canvas, TileKey key) noexcept {
    if (canvas == kCanvasInvalid || gAppState.canvases[canvas].id != canvas) {
        return nullptr;
    }
    CanvasState& state = gAppState.canvases[canvas];
    const auto found = state.tileIndices.find(key);
    return found == state.tileIndices.end() ? nullptr : &state.tiles[found->second];
}

[[nodiscard]] TileTransferSlot TileSlotFind(const std::array<TileSlot, kTileTransferSlotsMax>& slots,
                                            TileSlotState state) noexcept {
    const TileTransferSlot count = gAppState.transfers.count;
    for (TileTransferSlot i = 0; i < count; ++i) {
        if (slots[i].state == state) {
            return i;
        }
    }
    return count;
}

void TileJobsFinish() noexcept {
    ZoneScopedN("TileJobsFinish");
    TileTransfersState& transfers = gAppState.transfers;
    std::vector<Job> jobs;
    JobsTakeFinished(jobs);
    for (const Job& job : jobs) {
        if (job.type == JobType::TileRead) {
            TileSlot& slot = transfers.uploads[job.slot];
            TileState* tile = TileFind(slot.canvas, slot.key);
            if (tile && !job.failed) {
                slot.state = TileSlotState::Ready;
                continue;
            }
            if (tile) {
                tile->transfer &= ~TileTransfer::Load;
                TileAtlasCellSyncPinned(*tile);
            }
            slot.state = TileSlotState::Free;
        } else {
            TileSlot& slot = transfers.downloads[job.slot];
            if (TileState* tile = TileFind(slot.canvas, slot.key)) {
                tile->transfer &= ~TileTransfer::Cache;
                // Any edit since the download bumped `edits`, so the tile is still what was found empty.
                const bool current = !job.failed && tile->edits == tile->cacheEdits;
                if (current && job.empty && !StrokeHasTile(gAppState.stroke, slot.canvas, slot.key)) {
                    const Tile empty{
                        .canvas = slot.canvas,
                        .mip = 0,
                        .layer = static_cast<Layer>(slot.key >> kTileLayerBitOffset),
                        .gridPos = TileKeyGridPos(slot.key),
                    };
                    if (!TileDelete(empty)) {
                        MIDORI_LOG_WARN("empty tile {:#018x} not deleted", slot.key);
                    }
                } else {
                    if (current && !job.empty) {
                        tile->flags |= TileFlags::CachedDisk;
                    }
                    TileAtlasCellSyncPinned(*tile);
                }
            }
            slot.state = TileSlotState::Free;
        }
    }
}

// Uploads become Loaded once their GPU fence (COPY or DIRECT) passes; downloads then go to the writer.
void TileSlotsAdvance() noexcept {
    ZoneScopedN("TileSlotsAdvance");
    TileTransfersState& transfers = gAppState.transfers;
    const std::uint64_t completed = GraphicsCompletedFence();
    const std::uint64_t copyCompleted = GraphicsCopyCompletedFence();
    for (TileSlot& slot : transfers.uploads) {
        const std::uint64_t doneFence = slot.copyQueue ? copyCompleted : completed;
        if (slot.state == TileSlotState::Gpu && slot.fence <= doneFence) {
            if (TileState* tile = TileFind(slot.canvas, slot.key)) {
                tile->flags |= TileFlags::Loaded | TileFlags::Editable;
                tile->transfer &= ~TileTransfer::Load;
                TileAtlasCellSyncPinned(*tile);
            }
            slot.state = TileSlotState::Free;
        }
    }
    const TileTransferSlot slotCount = transfers.count;
    for (TileTransferSlot i = 0; i < slotCount; ++i) {
        TileSlot& slot = transfers.downloads[i];
        if (slot.state != TileSlotState::Gpu || slot.fence > completed) {
            continue;
        }
        if (!TileFind(slot.canvas, slot.key)) {
            slot.state = TileSlotState::Free;
            continue;
        }
        const CanvasState& dlCanvas = gAppState.canvases[slot.canvas];
        const bool isSel = TileKeyLayer(slot.key) == dlCanvas.selection && TileKeyMip(slot.key) == 0;
        JobSubmit(Job{
            .file = dlCanvas.cache,
            .key = slot.key,
            .pixels = GraphicsTileDownloadMemory(i),
            .slot = i,
            .canvas = slot.canvas,
            .type = JobType::TileWrite,
            .format = isSel ? PixelFormat::R8 : dlCanvas.pixelFormat,
            .failed = false,
            .empty = false,
        });
        slot.state = TileSlotState::Job;
    }
}

[[nodiscard]] bool TileIsActionNeeded(Canvas canvasId, TileKey key) noexcept {
    if (gAppState.stroke.canvas == canvasId && StrokeHasTile(gAppState.stroke, canvasId, key)) {
        return true;
    }
    const CanvasState& canvas = gAppState.canvases[canvasId];
    if (!canvas.compositeLoadWants.empty() && std::ranges::contains(canvas.compositeLoadWants, key)) {
        return true;
    }
    return canvas.history.pending != 0 || canvas.merge.result != kLayerInvalid;
}

// Read uploads take their cell now, not before the read, so a slow read holds no atlas space. The tile counts
// as Loaded from here: the next submit records its copy before any draw or stroke.
// Action-needed tiles may evict persisted visible tiles; passive visible tiles never thrash other visible tiles
// and yield their upload slot if the pool has no non-visible room.
void TileUploadsPlace() noexcept {
    ZoneScopedN("TileUploadsPlace");
    const TileTransferSlot slotCount = gAppState.transfers.count;
    for (TileTransferSlot i = 0; i < slotCount; ++i) {
        TileSlot& slot = gAppState.transfers.uploads[i];
        if (slot.state != TileSlotState::Ready) {
            continue;
        }
        TileState* tile = TileFind(slot.canvas, slot.key);
        if (!tile) {
            slot.state = TileSlotState::Free;
            continue;
        }
        const bool isSel = TileKeyLayer(slot.key) == gAppState.canvases[slot.canvas].selection
                        && TileKeyMip(slot.key) == 0;
        const bool forAction = TileIsActionNeeded(slot.canvas, slot.key);
        const TileAtlasCell cell = isSel ? SelectionAtlasCellTake(slot.canvas, slot.key, forAction)
                                         : TileAtlasCellTake(TileKeyMip(slot.key), slot.canvas, slot.key, forAction);
        if (cell == kTileAtlasCellInvalid) {
            const bool pending = isSel ? GraphicsSelectionAtlasPending() : GraphicsTileAtlasPending();
            if (!forAction && !pending) {
                tile->transfer &= ~TileTransfer::Load;
                TileAtlasCellSyncPinned(*tile);
                slot.state = TileSlotState::Free;
            }
            continue;
        }
        tile->cell = cell;
        // Deferred residency: keep tile !Loaded until TileSlotsAdvance observes the async COPY (or DIRECT) fence
        // complete, so DIRECT renders in parallel with COPY without ever sampling an in-flight upload slice.
        TileAtlasCellSyncPinned(*tile);
        if (tile->visibleFrame == gAppState.frame) {
            TileAtlasCellMarkVisible(cell);
        }
        slot.cell = cell;
        slot.state = TileSlotState::Record;
    }
}

// Persists modified tiles so they become evictable: off-screen tiles first, then visible non-action tiles when an
// Action is active or the color atlas is >= 75% full so Actions can always evict them if VRAM runs tight.
void TileCachesSchedule(CanvasState& canvas) noexcept {
    ZoneScopedN("TileCachesSchedule");
    if (!canvas.cache.env) {
        return;
    }
    auto& slots = gAppState.transfers.downloads;
    const auto scheduleTile = [&](TileState& tile) -> bool {
        if (!HasAnyFlag(tile.flags, TileFlags::Loaded) || TileAtlasCellIsConstant(tile.cell)
            || TilePersisted(tile.flags) || HasAnyFlag(tile.flags, TileFlags::Composite)
            || tile.transfer != TileTransfer::None || StrokeHasTile(gAppState.stroke, canvas.id, tile.key)) {
            return true;
        }
        const TileTransferSlot i = TileSlotFind(slots, TileSlotState::Free);
        if (i == gAppState.transfers.count) {
            return false;
        }
        slots[i] = TileSlot{
            .fence = 0,
            .key = tile.key,
            .cell = tile.cell,
            .canvas = canvas.id,
            .state = TileSlotState::Record,
        };
        tile.transfer |= TileTransfer::Cache;
        TileAtlasCellSyncPinned(tile);
        tile.cacheEdits = tile.edits;
        return true;
    };

    // Pass 1: off-screen modified tiles.
    for (TileState& tile : canvas.tiles) {
        if (tile.visibleFrame != gAppState.frame && !scheduleTile(tile)) {
            return;
        }
    }

    // Pass 2: proactively persist visible non-action modified tiles when an Action is active or atlas is tight.
    bool persistVisible = gAppState.stroke.canvas != kCanvasInvalid || canvas.history.pending != 0
                       || canvas.merge.result != kLayerInvalid;
    if (!persistVisible && gAppState.atlas.count >= gAppState.atlas.limit) {
        const std::uint32_t maxBlocks = std::uint32_t{gAppState.atlas.limit} * kTileAtlasPages * kTileAtlasBlocks;
        std::uint32_t usedBlocks = 0;
        for (std::uint32_t p = 0; p < std::uint32_t{gAppState.atlas.count} * kTileAtlasPages; ++p) {
            usedBlocks += static_cast<std::uint32_t>(std::popcount(gAppState.atlas.used[p]));
        }
        persistVisible = usedBlocks >= (maxBlocks / 4) * 3;
    }
    if (persistVisible) {
        for (TileState& tile : canvas.tiles) {
            if (tile.visibleFrame == gAppState.frame && !scheduleTile(tile)) {
                return;
            }
        }
    }
}

// Action-First load scheduler: Pass 1 queues tiles needed by an active Action (stroke/selection/history/merge);
// Pass 2 queues remaining passive visible viewport tiles.
void TileLoadsSchedule(CanvasState& canvas) noexcept {
    ZoneScopedN("TileLoadsSchedule");
    auto& slots = gAppState.transfers.uploads;
    const auto submitLoad = [&](TileState& tile) -> bool {
        if (tile.cell != kTileAtlasCellInvalid || tile.transfer != TileTransfer::None
            || HasAnyFlag(tile.flags, TileFlags::Composite)) {
            return true;
        }
        MIDORI_ASSERT(TilePersisted(tile.flags), "tile {:#018x} evicted unsaved", tile.key);
        const TileTransferSlot i = TileSlotFind(slots, TileSlotState::Free);
        if (i == gAppState.transfers.count) {
            return false;
        }
        const bool isSel = TileKeyLayer(tile.key) == canvas.selection && TileKeyMip(tile.key) == 0;
        JobSubmit(Job{
            .file = HasAnyFlag(tile.flags, TileFlags::CachedDisk) ? canvas.cache : canvas.file,
            .key = tile.key,
            .pixels = GraphicsTileUploadMemory(i),
            .slot = i,
            .canvas = canvas.id,
            .type = JobType::TileRead,
            .format = isSel ? PixelFormat::R8 : canvas.pixelFormat,
            .failed = false,
            .empty = false,
        });
        slots[i] = TileSlot{
            .fence = 0,
            .key = tile.key,
            .cell = kTileAtlasCellInvalid,
            .canvas = canvas.id,
            .state = TileSlotState::Job,
        };
        tile.transfer |= TileTransfer::Load;
        TileAtlasCellSyncPinned(tile);
        return true;
    };

    // Pass 1: active Action tiles (stroke + dirty composite sources) get upload slots first.
    if (gAppState.stroke.canvas == canvas.id) {
        for (const StrokeTile& st : gAppState.stroke.tiles) {
            if (st.cell != kTileAtlasCellInvalid) {
                continue;
            }
            if (const auto found = canvas.tileIndices.find(st.key); found != canvas.tileIndices.end()) {
                if (!submitLoad(canvas.tiles[found->second])) {
                    return;
                }
            }
        }
    }
    for (const TileKey key : canvas.compositeLoadWants) {
        if (const auto found = canvas.tileIndices.find(key); found != canvas.tileIndices.end()) {
            if (!submitLoad(canvas.tiles[found->second])) {
                return;
            }
        }
    }

    // Pass 2: passive visible tiles — only schedule when the pool actually has an aligned run of non-visible room
    // for the tile's mip level (below limit, a free run, or an off-screen evictable run) so fragmented pages with
    // only smaller mip holes never cause a mip-0 load -> fail -> reload loop. Active Action tiles in Pass 1 bypass
    // this and can evict visible tiles.
    std::array<bool, kTileMipMax> colorRoomByMip{};
    if (gAppState.atlas.count < gAppState.atlas.limit) {
        colorRoomByMip.fill(true);
    } else {
        const TileAtlasState& atlas = gAppState.atlas;
        const std::uint32_t pageEnd = std::uint32_t{atlas.count} * kTileAtlasPages;
        for (std::uint32_t p = kTileAtlasPageClear + 1; p < pageEnd; ++p) {
            const std::uint64_t used = atlas.used[p];
            const std::uint64_t blocked = atlas.visible[p] | atlas.pinned[p];
            if (used == 0 || blocked == 0) {
                colorRoomByMip.fill(true);
                break;
            }
            for (TileMip m = 1; m < kTileMipMax; ++m) {
                if (colorRoomByMip[m]) {
                    continue;
                }
                const std::uint8_t blocks = TileAtlasLevelBlocks(m);
                const std::uint64_t runMask = (std::uint64_t{1} << blocks) - 1;
                for (unsigned b = 0; b < kTileAtlasBlocks; b += blocks) {
                    if (((used >> b) & runMask) == 0 || ((blocked >> b) & runMask) == 0) {
                        colorRoomByMip[m] = true;
                        break;
                    }
                }
            }
        }
    }
    const auto selPassiveRoom = []() noexcept {
        const SelectionAtlasState& sel = gAppState.selectionAtlas;
        if (sel.count < sel.limit) {
            return true;
        }
        const std::uint32_t chunkEnd = std::uint32_t{sel.count} * kSelectionAtlasChunks;
        for (std::uint32_t c = 0; c < chunkEnd; ++c) {
            if (~sel.used[c] != 0 || (sel.used[c] & ~(sel.visible[c] | sel.pinned[c])) != 0) {
                return true;
            }
        }
        return false;
    };
    const bool hasAnyColorRoom = std::ranges::any_of(colorRoomByMip, [](bool r) { return r; });
    const bool hasSelRoom = selPassiveRoom();
    if (!hasAnyColorRoom && !hasSelRoom) {
        return;
    }
    for (TileState& tile : canvas.tiles) {
        if (tile.visibleFrame != gAppState.frame) {
            continue;
        }
        const TileMip mip = TileKeyMip(tile.key);
        const bool isSel = TileKeyLayer(tile.key) == canvas.selection && mip == 0;
        if (isSel ? !hasSelRoom : !colorRoomByMip[mip]) {
            continue;
        }
        if (!submitLoad(tile)) {
            return;
        }
    }
}

// Loaded, current level-0 root tiles get their missing level 1-3 tiles, built by the next submit, which views zoomed
// out draw instead of level 0. Composites like their source, an evicted one is built again. Up to `budget` level-0
// tiles per update, shared by every canvas.
void TileMipsSchedule(CanvasState& canvas, std::uint32_t& budget) noexcept {
    ZoneScopedN("TileMipsSchedule");
    const Layer root = canvas.layersOrder.back();
    for (std::uint32_t i = 0; i < canvas.tiles.size() && budget > 0; ++i) {
        // Copied: TileInsert grows `tiles`.
        const TileKey key = canvas.tiles[i].key;
        if (TileKeyMip(key) != 0 || TileKeyLayer(key) != root || !HasAnyFlag(canvas.tiles[i].flags, TileFlags::Loaded)
            || HasAnyFlag(canvas.tiles[i].flags, TileFlags::Dirty) || std::ranges::contains(canvas.mipBuilds, key)) {
            continue;
        }
        // Missing, evicted, or inserted by a queue the submit dropped.
        bool missing = false;
        for (TileMip mip = 1; mip < kTileMipMax; ++mip) {
            const auto found = canvas.tileIndices.find(TileKeyWithMip(key, mip));
            missing = missing || found == canvas.tileIndices.end()
                   || !HasAnyFlag(canvas.tiles[found->second].flags, TileFlags::Loaded);
        }
        if (!missing) {
            canvas.tiles[i].flags |= TileFlags::MipsLoaded;
            continue;
        }
        // Queued first, so taking the cells cannot evict the source.
        canvas.mipBuilds.push_back(key);
        --budget;
        for (TileMip mip = 1; mip < kTileMipMax; ++mip) {
            const TileKey mipKey = TileKeyWithMip(key, mip);
            const auto found = canvas.tileIndices.find(mipKey);
            if (found != canvas.tileIndices.end() && canvas.tiles[found->second].cell != kTileAtlasCellInvalid) {
                continue;
            }
            const TileAtlasCell cell = TileAtlasCellTake(mip, canvas.id, mipKey, true);
            if (cell == kTileAtlasCellInvalid) {
                return;
            }
            if (found != canvas.tileIndices.end()) {
                canvas.tiles[found->second].cell = cell;
                continue;
            }
            TileInsert(canvas, mipKey, cell).flags = TileFlags::Composite;
        }
    }
}

// The composite tile `key`, with a cell, made if missing; null when no cell can be taken. Kept from eviction until the
// submit records it.
[[nodiscard]] TileState* CompositeTileTake(CanvasState& canvas, TileKey key, bool forAction) noexcept {
    auto found = canvas.tileIndices.find(key);
    if (found == canvas.tileIndices.end()) {
        const TileAtlasCell cell = TileAtlasCellTake(0, canvas.id, key, forAction);
        if (cell == kTileAtlasCellInvalid) {
            return nullptr;
        }
        TileState& tile = TileInsert(canvas, key, cell);
        tile.flags = TileFlags::Composite | TileFlags::Dirty;
        return &tile;
    }
    TileState& tile = canvas.tiles[found->second];
    tile.visibleFrame = gAppState.frame;
    TileAtlasCellMarkVisible(tile.cell);
    if (tile.cell == kTileAtlasCellInvalid) {
        tile.cell = TileAtlasCellTake(0, canvas.id, key, forAction);
        if (tile.cell == kTileAtlasCellInvalid) {
            return nullptr;
        }
        tile.flags |= TileFlags::Dirty;
    }
    return &tile;
}

// Readies `folder`'s composite at `gridPos` (level-0 key, layer bits zero): wants the tiles of its shown children
// there, readies its children folders not current, and takes its tile, queued in `queue` after theirs. False when
// nothing it shows has a tile there: its tile is deleted then. `ready` turns false while a source still streams in or
// a cell cannot be taken.
bool CompositePrepare(CanvasState& canvas, Layer folder, TileKey gridPos, bool& ready,
                      std::vector<TileKey>& queue, bool forAction = false) noexcept {
    const Layer top = canvas.layerHeights[folder];
    const auto bottom = static_cast<int>(top) - canvas.layers[folder].descendants;
    bool content = false;
    // Its children, top first: past each one, the layers inside it.
    for (int h = static_cast<int>(top) - 1; h >= bottom;
         h -= canvas.layers[canvas.layersOrder[static_cast<std::size_t>(h)]].descendants + 1) {
        const Layer child = canvas.layersOrder[static_cast<std::size_t>(h)];
        const LayerState& layer = canvas.layers[child];
        if (HasAnyFlag(layer.flags, LayerFlags::Hidden) || layer.opacity <= 0.0f) {
            continue;
        }
        const auto found = canvas.tileIndices.find(TileGridPosLayerKey(gridPos, child));
        if (HasAnyFlag(layer.flags, LayerFlags::Folder)) {
            if (found != canvas.tileIndices.end()) {
                TileState& tile = canvas.tiles[found->second];
                if (HasAnyFlag(tile.flags, TileFlags::Loaded) && !HasAnyFlag(tile.flags, TileFlags::Dirty)) {
                    tile.visibleFrame = gAppState.frame;
    TileAtlasCellMarkVisible(tile.cell);
                    content = true;
                    continue;
                }
            }
            content = CompositePrepare(canvas, child, gridPos, ready, queue, forAction) || content;
            continue;
        }
        if (found == canvas.tileIndices.end()) {
            continue;
        }
        TileState& tile = canvas.tiles[found->second];
        tile.visibleFrame = gAppState.frame;
        TileAtlasCellMarkVisible(tile.cell);
        // A newly created tile (TileNew) already has a cell and is cleared by RecordTileCreates before
        // RecordComposites runs in the same submit, so it does not need to wait an extra frame.
        const bool sourceReady = (HasAnyFlag(tile.flags, TileFlags::Loaded) || tile.cell != kTileAtlasCellInvalid)
                              && !HasAnyFlag(tile.transfer, TileTransfer::Load);
        if (!sourceReady && tile.cell == kTileAtlasCellInvalid) {
            canvas.compositeLoadWants.push_back(tile.key);
        }
        ready = ready && sourceReady;
        content = true;
    }
    const TileKey key = TileGridPosLayerKey(gridPos, folder);
    if (!content) {
        const Tile tile{.canvas = canvas.id, .mip = 0, .layer = folder, .gridPos = TileKeyGridPos(gridPos)};
        if (!TileDelete(tile)) {
            MIDORI_LOG_WARN("composite tile {:#018x} not deleted", key);
        }
        return false;
    }
    if (!ready) {
        // Sources are still streaming in: do not allocate and pin a destination composite cell until all sources
        // are ready, otherwise un-ready composite shells fill and pin the entire atlas and deadlock source uploads.
        return true;
    }
    if (!CompositeTileTake(canvas, key, forAction)) {
        ready = false;
        return true;
    }
    queue.push_back(key);
    return true;
}

// The root composites of the grid positions shown whose content changed, or that a view needs while they have no cell:
// at level 0, or at a level whose tile is not loaded. The stroke's positions go first, so painting shows every frame.
// Up to `budget` positions per update, shared by every canvas.
void TileCompositesSchedule(CanvasState& canvas, std::uint32_t& budget) noexcept {
    canvas.compositeLoadWants.clear();
    canvas.compositeActivePositions.clear();
    if (canvas.compositeWants.empty()) {
        return;
    }
    ZoneScopedN("TileCompositesSchedule");
    const Layer root = canvas.layersOrder.back();
    const StrokeState& stroke = gAppState.stroke;
    const bool hasActiveStroke =
        stroke.canvas == canvas.id && stroke.layer != canvas.selection && !stroke.tiles.empty();
    auto strokeEnd = canvas.compositeWants.begin();
    if (hasActiveStroke) {
        const auto isStrokeWant = [&](const CompositeWant& want) {
            return StrokeTileFindIndex(stroke, TileGridPosLayerKey(want.gridPos, stroke.layer)) != kStrokeTileInvalid;
        };
        strokeEnd = std::ranges::stable_partition(canvas.compositeWants, isStrokeWant).begin();
    }
    constexpr std::uint32_t kCompositePendingMax = 8; // bound concurrent unready positions so sources never thrash VRAM
    std::uint32_t pendingPositions = 0;
    std::vector<TileKey> queue;
    for (auto it = canvas.compositeWants.begin(); it != canvas.compositeWants.end(); ++it) {
        const bool strokeTile = it < strokeEnd;
        if (!strokeTile && budget == 0) {
            return;
        }
        const CompositeWant& want = *it;
        const TileKey key = TileGridPosLayerKey(want.gridPos, root);
        if (std::ranges::contains(canvas.composites, key)) {
            continue;
        }
        const auto found = canvas.tileIndices.find(key);
        if (found != canvas.tileIndices.end()) {
            const TileState& tile = canvas.tiles[found->second];
            const auto level = canvas.tileIndices.find(TileKeyWithMip(key, want.level));
            const bool levelShown = want.level != 0 && level != canvas.tileIndices.end()
                                 && HasAnyFlag(canvas.tiles[level->second].flags, TileFlags::Loaded);
            if (!HasAnyFlag(tile.flags, TileFlags::Dirty) && (tile.cell != kTileAtlasCellInvalid || levelShown)) {
                continue;
            }
        }
        bool ready = true;
        queue.clear();
        const std::size_t loadWantsBefore = canvas.compositeLoadWants.size();
        // Protect this position's sibling sources while CompositePrepare allocates destination cells.
        canvas.compositeActivePositions.push_back(want.gridPos);
        // A position whose layers are all hidden lost its tile and queues nothing.
        if (!CompositePrepare(canvas, root, want.gridPos, ready, queue, true)) {
            canvas.compositeActivePositions.pop_back();
            continue;
        }
        if (!ready) {
            if (!strokeTile && pendingPositions >= kCompositePendingMax) {
                canvas.compositeLoadWants.resize(loadWantsBefore);
                canvas.compositeActivePositions.pop_back();
                continue;
            }
            ++pendingPositions;
        }
        // Every non-stroke position tried counts, ready or not: the tiles the tries want must fit the atlas. Zoomed far
        // out, the positions shown would otherwise want more level-0 tiles than it holds, keep each other's from
        // loading and never finish. Active stroke tiles are already resident and must composite together to avoid
        // tile-boundary tearing during large transforms.
        if (!strokeTile) {
            --budget;
        }
        if (ready && !queue.empty()) {
            canvas.composites.insert(canvas.composites.end(), queue.begin(), queue.end());
        }
    }
}

// The grid positions of the canvas's merge whose sources are loaded get their result tile and go to the next submit,
// up to `budget` per update; the next ones up to kMergeWindow want their sources meanwhile. A folder flattened is
// composited there first. Positions where nothing shows are dropped. Once every result tile is composited, the result
// takes the sources' place.
void TileMergesSchedule(CanvasState& canvas, std::uint32_t& budget) noexcept {
    LayerMergeState& merge = canvas.merge;
    if (merge.result == kLayerInvalid) {
        return;
    }
    ZoneScopedN("TileMergesSchedule");
    if (merge.remaining.empty() && merge.queued.empty()) {
        LayerMergeFinish(canvas);
        return;
    }
    std::vector<TileKey> queue;
    std::size_t looked = 0;
    for (auto it = merge.remaining.begin(); it != merge.remaining.end() && looked < kMergeWindow && budget > 0;) {
        ++looked;
        const TileKey gridPos = *it;
        canvas.compositeActivePositions.push_back(gridPos);
        bool ready = true;
        if (merge.lower == kLayerInvalid) {
            const auto found = canvas.tileIndices.find(TileGridPosLayerKey(gridPos, merge.upper));
            if (found == canvas.tileIndices.end() || !HasAnyFlag(canvas.tiles[found->second].flags, TileFlags::Loaded)
                || HasAnyFlag(canvas.tiles[found->second].flags, TileFlags::Dirty)) {
                queue.clear();
                if (!CompositePrepare(canvas, merge.upper, gridPos, ready, queue, true)) {
                    canvas.compositeActivePositions.pop_back();
                    it = merge.remaining.erase(it);
                    continue;
                }
                for (const TileKey key : queue) {
                    if (ready && !std::ranges::contains(canvas.composites, key)) {
                        canvas.composites.push_back(key);
                    }
                }
                ++it;
                continue;
            }
            canvas.tiles[found->second].visibleFrame = gAppState.frame;
            TileAtlasCellMarkVisible(canvas.tiles[found->second].cell);
        } else {
            bool any = false;
            for (const Layer layer : {merge.lower, merge.upper}) {
                const auto found = canvas.tileIndices.find(TileGridPosLayerKey(gridPos, layer));
                if (found == canvas.tileIndices.end()) {
                    continue;
                }
                TileState& tile = canvas.tiles[found->second];
                tile.visibleFrame = gAppState.frame;
                TileAtlasCellMarkVisible(tile.cell);
                const bool sourceReady = HasAnyFlag(tile.flags, TileFlags::Loaded)
                                      && !HasAnyFlag(tile.transfer, TileTransfer::Load);
                if (!sourceReady && tile.cell == kTileAtlasCellInvalid) {
                    canvas.compositeLoadWants.push_back(tile.key);
                }
                ready = ready && sourceReady;
                any = true;
            }
            if (!any) {
                canvas.compositeActivePositions.pop_back();
                it = merge.remaining.erase(it);
                continue;
            }
        }
        if (!ready) {
            ++it;
            continue;
        }
        // Left by a submit that found a source gone, it keeps its cell.
        const TileKey key = TileGridPosLayerKey(gridPos, merge.result);
        if (!canvas.tileIndices.contains(key)) {
            const TileAtlasCell cell = TileAtlasCellTake(0, canvas.id, key, true);
            if (cell == kTileAtlasCellInvalid) {
                return;
            }
            TileInsert(canvas, key, cell);
        }
        merge.queued.push_back(gridPos);
        it = merge.remaining.erase(it);
        --budget;
    }
}

void TileAtlasRelieve() noexcept {
    const TileAtlasState& atlas = gAppState.atlas;
    const std::uint32_t colorMaxBlocks = std::uint32_t{atlas.limit} * kTileAtlasPages * kTileAtlasBlocks;
    const std::uint32_t colorHigh = (colorMaxBlocks / 8) * 7;
    const std::uint32_t colorLow = (colorMaxBlocks / 4) * 3;
    std::uint32_t used = 0;
    for (std::uint32_t page = 0; page < std::uint32_t{atlas.count} * kTileAtlasPages; ++page) {
        used += static_cast<std::uint32_t>(std::popcount(atlas.used[page]));
    }
    if (used > colorHigh) {
        ZoneScopedN("TileAtlasRelieve");
        struct Candidate {
            std::uint32_t visibleFrame;
            std::uint32_t index;
            Canvas canvas;
        };
        std::vector<Candidate> candidates;
        for (const CanvasState& canvas : gAppState.canvases) {
            if (canvas.id == kCanvasInvalid) {
                continue;
            }
            for (std::uint32_t i = 0; i < canvas.tiles.size(); ++i) {
                if (!TileAtlasCellIsSelection(canvas.tiles[i].cell) && TileEvictable(canvas.id, canvas.tiles[i])) {
                    candidates.push_back(
                        {.visibleFrame = canvas.tiles[i].visibleFrame, .index = i, .canvas = canvas.id});
                }
            }
        }
        std::ranges::sort(candidates, {}, &Candidate::visibleFrame);
        for (const Candidate& candidate : candidates) {
            if (used <= colorLow) {
                break;
            }
            TileState& tile = gAppState.canvases[candidate.canvas].tiles[candidate.index];
            used -= TileAtlasLevelBlocks(TileAtlasCellLevel(tile.cell));
            TileEvict(tile);
        }
    }

    const SelectionAtlasState& sel = gAppState.selectionAtlas;
    const std::uint32_t selMaxPages = std::uint32_t{sel.limit} * kSelectionAtlasPages;
    const std::uint32_t selHigh = (selMaxPages / 8) * 7;
    const std::uint32_t selLow = (selMaxPages / 4) * 3;
    std::uint32_t selUsed = 0;
    for (std::uint32_t c = 0; c < std::uint32_t{sel.count} * kSelectionAtlasChunks; ++c) {
        selUsed += static_cast<std::uint32_t>(std::popcount(sel.used[c]));
    }
    if (selUsed > selHigh) {
        ZoneScopedN("SelectionAtlasRelieve");
        struct Candidate {
            std::uint32_t visibleFrame;
            std::uint32_t index;
            Canvas canvas;
        };
        std::vector<Candidate> candidates;
        for (const CanvasState& canvas : gAppState.canvases) {
            if (canvas.id == kCanvasInvalid) {
                continue;
            }
            for (std::uint32_t i = 0; i < canvas.tiles.size(); ++i) {
                if (TileAtlasCellIsSelection(canvas.tiles[i].cell) && TileEvictable(canvas.id, canvas.tiles[i])) {
                    candidates.push_back(
                        {.visibleFrame = canvas.tiles[i].visibleFrame, .index = i, .canvas = canvas.id});
                }
            }
        }
        std::ranges::sort(candidates, {}, &Candidate::visibleFrame);
        for (const Candidate& candidate : candidates) {
            if (selUsed <= selLow) {
                break;
            }
            TileState& tile = gAppState.canvases[candidate.canvas].tiles[candidate.index];
            --selUsed;
            TileEvict(tile);
        }
    }
}

} // namespace

Result<Canvas> CanvasNew() noexcept {
    ZoneScopedN("CanvasNew");
    const auto canvas = CanvasSlotTake();
    if (canvas) {
        LayersInit(gAppState.canvases[*canvas]);
    }
    return canvas;
}

Result<Canvas> CanvasOpen(const std::filesystem::path& path) noexcept {
    ZoneScopedN("CanvasOpen");
    const auto opened = CanvasSlotTake();
    if (!opened) {
        return std::unexpected(opened.error());
    }
    CanvasState& canvas = gAppState.canvases[*opened];
    const auto file = CanvasFileOpen(path, false, Error::CanvasOpenFailed, MDBX_ENV_DEFAULTS);
    if (!file) {
        CanvasDestroy(*opened);
        return std::unexpected(file.error());
    }
    canvas.file = *file;

    MDBX_txn* txn = nullptr;
    if (const int rc = mdbx_txn_begin(canvas.file.env, nullptr, MDBX_TXN_RDONLY, &txn); rc != MDBX_SUCCESS) {
        LogMdbx("mdbx_txn_begin", rc);
        CanvasDestroy(*opened);
        return std::unexpected(Error::CanvasOpenFailed);
    }
    // MDBX_SUCCESS: the entry is there but holds no valid canvas data.
    const auto fail = [&path, txn, canvasId = *opened](const char* what, int rc,
                                                       Error error = Error::CanvasOpenFailed) {
        MIDORI_LOG_ERROR("CanvasOpen {}: {}: {}", PathUtf8(path), what,
                         rc == MDBX_SUCCESS ? "invalid data" : mdbx_strerror(rc));
        mdbx_txn_abort(txn);
        CanvasDestroy(canvasId);
        return std::unexpected(error);
    };

    const auto headerKey = std::to_underlying(CanvasFileMeta::Header);
    MDBX_val key = Val(headerKey);
    MDBX_val value{};
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc != MDBX_SUCCESS) {
        return fail("header", rc);
    }
    CanvasFileHeader header{};
    if (value.iov_len != sizeof(header)) {
        return fail("header", MDBX_SUCCESS);
    }
    std::memcpy(&header, value.iov_base, sizeof(header));
    if (header.magic != kCanvasFileMagic || header.version > kCanvasFileVersion
        || header.pixelFormat != PixelFormat::RGBA8 || header.largestLayer > kLayerMax) {
        return fail("header", MDBX_SUCCESS);
    }
    canvas.largestLayer = header.largestLayer;
    canvas.pixelFormat = header.pixelFormat;

    const auto orderKey = std::to_underlying(CanvasFileMeta::LayersOrder);
    key = Val(orderKey);
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc != MDBX_SUCCESS) {
        return fail("layers order", rc);
    }
    if (value.iov_len % sizeof(Layer) != 0) {
        return fail("layers order", MDBX_SUCCESS);
    }
    canvas.layersOrder.resize(value.iov_len / sizeof(Layer));
    if (value.iov_len != 0) {
        std::memcpy(canvas.layersOrder.data(), value.iov_base, value.iov_len);
    }
    std::vector<bool> inOrder(canvas.largestLayer);
    for (const Layer id : canvas.layersOrder) {
        if (id >= canvas.largestLayer || inOrder[id]) {
            return fail("layers order", MDBX_SUCCESS);
        }
        inOrder[id] = true;
    }

    // A tag exists by its name, which is never empty. Tiles keep only the tags that exist.
    const auto tagNamesKey = std::to_underlying(CanvasFileMeta::TagNames);
    key = Val(tagNamesKey);
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc == MDBX_SUCCESS) {
        if (value.iov_len != sizeof(canvas.tagNames)) {
            return fail("tag names", MDBX_SUCCESS);
        }
        std::memcpy(canvas.tagNames.data(), value.iov_base, value.iov_len);
        for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
            canvas.tagNames[tag].back() = '\0';
            if (canvas.tagNames[tag][0] != '\0') {
                canvas.tags |= std::uint64_t{1} << tag;
            }
        }
    } else if (rc != MDBX_NOTFOUND) {
        return fail("tag names", rc);
    }
    const auto tagTilesKey = std::to_underlying(CanvasFileMeta::TagTiles);
    key = Val(tagTilesKey);
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc == MDBX_SUCCESS) {
        if (value.iov_len % sizeof(TagTile) != 0) {
            return fail("tag tiles", MDBX_SUCCESS);
        }
        canvas.tagTiles.resize(value.iov_len / sizeof(TagTile));
        if (value.iov_len != 0) {
            std::memcpy(canvas.tagTiles.data(), value.iov_base, value.iov_len);
        }
        for (TagTile& tile : canvas.tagTiles) {
            tile.tags &= canvas.tags;
        }
        std::erase_if(canvas.tagTiles, [](const TagTile& tile) { return tile.tags == 0; });
        if (std::ranges::adjacent_find(canvas.tagTiles, std::ranges::greater_equal{}, &TagTile::gridPos)
            != canvas.tagTiles.end()) {
            return fail("tag tiles", MDBX_SUCCESS);
        }
    } else if (rc != MDBX_NOTFOUND) {
        return fail("tag tiles", rc);
    }
    for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
        canvas.tagHues[tag] = TagHueDefault(tag);
    }
    const auto tagHuesKey = std::to_underlying(CanvasFileMeta::TagHues);
    key = Val(tagHuesKey);
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc == MDBX_SUCCESS) {
        if (value.iov_len != sizeof(canvas.tagHues)) {
            return fail("tag hues", MDBX_SUCCESS);
        }
        std::memcpy(canvas.tagHues.data(), value.iov_base, value.iov_len);
        for (float& hue : canvas.tagHues) {
            hue = std::isfinite(hue) ? std::clamp(hue, 0.0f, 1.0f) : 0.0f;
        }
    } else if (rc != MDBX_NOTFOUND) {
        return fail("tag hues", rc);
    }
    TagIslandsBuild(canvas);
    const auto exportZonesKey = std::to_underlying(CanvasFileMeta::ExportZones);
    key = Val(exportZonesKey);
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc == MDBX_SUCCESS) {
        const std::span<const std::byte> bytes(static_cast<const std::byte*>(value.iov_base), value.iov_len);
        if (!ExportZonesDeserialize(bytes, canvas.exportZones)) {
            return fail("export zones", MDBX_SUCCESS);
        }
        canvas.nextExportZoneId = static_cast<std::uint32_t>(canvas.exportZones.size()) + 1;
    } else if (rc != MDBX_NOTFOUND) {
        return fail("export zones", rc);
    }
    const auto rulersKey = std::to_underlying(CanvasFileMeta::Rulers);
    key = Val(rulersKey);
    if (const int rc = mdbx_get(txn, canvas.file.metaDbi, &key, &value); rc == MDBX_SUCCESS) {
        const std::span<const std::byte> bytes(static_cast<const std::byte*>(value.iov_base), value.iov_len);
        if (!RulersDeserialize(bytes, canvas.rulers)) {
            return fail("rulers", MDBX_SUCCESS);
        }
        canvas.nextRulerId = static_cast<std::uint32_t>(canvas.rulers.size()) + 1;
    } else if (rc != MDBX_NOTFOUND) {
        return fail("rulers", rc);
    }

    // Out of the order, only Deleted layers have an entry; with no history left to bring them back, they are purged.
    std::vector<bool> stored(canvas.largestLayer);
    MDBX_cursor* cursor = nullptr;
    if (const int rc = mdbx_cursor_open(txn, canvas.file.layersDbi, &cursor); rc != MDBX_SUCCESS) {
        return fail("layers", rc);
    }
    int rc = mdbx_cursor_get(cursor, &key, &value, MDBX_FIRST);
    for (; rc == MDBX_SUCCESS; rc = mdbx_cursor_get(cursor, &key, &value, MDBX_NEXT)) {
        std::uint32_t id{};
        std::memcpy(&id, key.iov_base, sizeof(id));
        if (key.iov_len != sizeof(id) || id >= canvas.largestLayer || value.iov_len != sizeof(LayerFileEntry)) {
            break;
        }
        LayerFileEntry entry{};
        std::memcpy(&entry, value.iov_base, sizeof(entry));
        if (inOrder[id] == HasAnyFlag(entry.flags, LayerFlags::Deleted)) {
            break;
        }
        // tileCount is recounted from the tiles below.
        canvas.layers[id] = LayerState{
            .opacity = entry.opacity,
            .contentGeneration = entry.contentGeneration,
            .tileCount = 0,
            .descendants = entry.descendants,
            .blendMode = entry.blendMode,
            .flags = inOrder[id] ? entry.flags : entry.flags | LayerFlags::Purged,
        };
        canvas.layerNames[id] = entry.name;
        canvas.layerNames[id].back() = '\0';
        stored[id] = true;
    }
    mdbx_cursor_close(cursor);
    if (rc != MDBX_NOTFOUND) {
        return fail("layers", rc);
    }
    for (const Layer id : canvas.layersOrder) {
        if (!stored[id]) {
            return fail("layers", MDBX_SUCCESS);
        }
    }

    // Version 2 has no root folder; canvases made new never had a layer, their tiles are layer 0's.
    if (header.version < 3 && canvas.layersOrder.empty()) {
        if (canvas.largestLayer != 0) {
            return fail("layers order", MDBX_SUCCESS);
        }
        LayersInit(canvas);
        inOrder.assign(canvas.largestLayer, true);
        stored.assign(canvas.largestLayer, true);
    } else if (header.version < 3) {
        if (canvas.largestLayer == kLayerMax) {
            return fail("layers order", MDBX_SUCCESS);
        }
        const Layer root = canvas.largestLayer++;
        canvas.layers[root] = LayerState{
            .descendants = static_cast<Layer>(canvas.layersOrder.size()),
            .flags = LayerFlags::Folder | LayerFlags::Internal | LayerFlags::Dirty,
        };
        canvas.layerNames[root] = LayerName("Canvas");
        canvas.layersOrder.push_back(root);
        inOrder.push_back(true);
        stored.push_back(true);
    }
    // The root tops the order around everything else; every folder sits inside the one around it.
    if (canvas.layersOrder.empty()) {
        return fail("layers order", MDBX_SUCCESS);
    }
    std::vector<std::size_t> bottoms; // of the folders around the height, innermost last
    for (std::size_t h = canvas.layersOrder.size(); h-- > 0;) {
        const LayerState& layer = canvas.layers[canvas.layersOrder[h]];
        const bool top = h == canvas.layersOrder.size() - 1;
        if (top != HasAnyFlag(layer.flags, LayerFlags::Internal)
            || (top && (!HasAnyFlag(layer.flags, LayerFlags::Folder) || layer.descendants != h))) {
            return fail("layers order", MDBX_SUCCESS);
        }
        while (!bottoms.empty() && bottoms.back() > h) {
            bottoms.pop_back();
        }
        if (!HasAnyFlag(layer.flags, LayerFlags::Folder)) {
            continue;
        }
        if (layer.descendants > h || (!bottoms.empty() && h - layer.descendants < bottoms.back())) {
            return fail("layers order", MDBX_SUCCESS);
        }
        bottoms.push_back(h - layer.descendants);
    }
    // Purged ids stay taken until the next save deletes them.
    for (Layer id = canvas.largestLayer; id-- > 0;) {
        if (!inOrder[id] && !stored[id]) {
            canvas.freeLayers.push_back(id);
        }
    }
    LayersIndex(canvas);
    canvas.activeLayer =
        canvas.layersOrder.size() > 1 ? canvas.layersOrder[canvas.layersOrder.size() - 2] : kLayerInvalid;

    if (rc = mdbx_cursor_open(txn, canvas.file.tilesDbi, &cursor); rc != MDBX_SUCCESS) {
        return fail("tiles", rc);
    }
    rc = mdbx_cursor_get(cursor, &key, &value, MDBX_FIRST);
    for (; rc == MDBX_SUCCESS; rc = mdbx_cursor_get(cursor, &key, &value, MDBX_NEXT)) {
        if (key.iov_len != sizeof(TileKey)) {
            break;
        }
        TileKey tileKey{};
        std::memcpy(&tileKey, key.iov_base, sizeof(tileKey));
        // Decoding checks the content when the tile is read.
        if (value.iov_len == 0) {
            break;
        }
        // A purged layer's tiles stay in the file until the next save deletes its range.
        if (TileKeyLayer(tileKey) >= canvas.largestLayer || !inOrder[TileKeyLayer(tileKey)]) {
            continue;
        }
        canvas.tileIndices.emplace(tileKey, static_cast<std::uint32_t>(canvas.tiles.size()));
        canvas.tiles.push_back(TileState{
            .key = tileKey,
            .edits = 0,
            .cacheEdits = 0,
            .saveEdits = 0,
            .visibleFrame = gAppState.frame,
            .cell = kTileAtlasCellInvalid,
            .flags = TileFlags::Saved,
            .transfer = TileTransfer::None,
        });
        ++canvas.layers[TileKeyLayer(tileKey)].tileCount;
    }
    mdbx_cursor_close(cursor);
    if (rc != MDBX_NOTFOUND) {
        return fail("tiles", rc);
    }
    mdbx_txn_abort(txn);
    canvas.path = path;
    return *opened;
}

Result<void> CanvasSave(Canvas canvas) noexcept {
    ZoneScopedN("CanvasSave");
    CanvasState& state = gAppState.canvases[canvas];
    MIDORI_ASSERT(state.id == canvas && state.file.env, "canvas {} has no file", canvas);
    // The result's tiles would be written without its layer.
    if (state.merge.result != kLayerInvalid) {
        return std::unexpected(Error::CanvasBusy);
    }
    std::vector<TileKey> empties;
    if (const auto res = CanvasFileWrite(state, state.file, false, empties); !res) {
        return res;
    }
    CanvasEmptiesDelete(state, empties);
    CanvasMarkSaved(state);
    return {};
}

Result<void> CanvasBackup(Canvas canvas, const std::filesystem::path& path) noexcept {
    ZoneScopedN("CanvasBackup");
    CanvasState& state = gAppState.canvases[canvas];
    MIDORI_ASSERT(state.id == canvas, "invalid canvas {}", canvas);
    if (state.merge.result != kLayerInvalid) {
        return std::unexpected(Error::CanvasBusy);
    }
    std::vector<TileKey> empties;
    if (const auto written = CanvasFileWriteAside(state, path, empties); !written) {
        return written;
    }
    const std::string original = PathUtf8(state.path);
    std::ofstream note(CanvasBackupNote(path), std::ios::binary | std::ios::trunc);
    note.write(original.data(), static_cast<std::streamsize>(original.size()));
    if (!note) {
        MIDORI_LOG_ERROR("CanvasBackup: writing the note beside {} failed", PathUtf8(path));
        return std::unexpected(Error::CanvasSaveFailed);
    }
    return {};
}

std::filesystem::path CanvasBackupNote(const std::filesystem::path& backup) noexcept {
    std::filesystem::path note = backup;
    note.replace_extension(".txt");
    return note;
}

void CanvasBackupRemove(const std::filesystem::path& backup) noexcept {
    if (backup.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(backup, ec);
    std::filesystem::remove(CanvasBackupNote(backup), ec);
}

Result<Canvas> CanvasSaveAs(Canvas canvas, const std::filesystem::path& path) noexcept {
    ZoneScopedN("CanvasSaveAs");
    CanvasState& state = gAppState.canvases[canvas];
    MIDORI_ASSERT(state.id == canvas, "invalid canvas {}", canvas);
    if (state.merge.result != kLayerInvalid) {
        return std::unexpected(Error::CanvasBusy);
    }
    std::error_code ec;
    // A recovered canvas's file is its autosave, never the one `path` names.
    if (state.file.env && state.recovered.empty() && std::filesystem::equivalent(path, state.path, ec)) {
        if (const auto res = CanvasSave(canvas); !res) {
            return std::unexpected(res.error());
        }
        return canvas;
    }
    std::vector<TileKey> empties;
    if (const auto written = CanvasFileWriteAside(state, path, empties); !written) {
        return std::unexpected(written.error());
    }

    // Readers may still be loading tiles from the old file.
    JobsWaitIdle();
    gCacheQoiBytes[canvas].store(0, std::memory_order_relaxed);
    CanvasFileClose(state.file);
    CanvasBackupRemove(state.recovered);
    state.recovered.clear();
    state.path = path;
    CanvasEmptiesDelete(state, empties);
    CanvasMarkSaved(state);
    const auto reopened = CanvasFileOpen(path, false, Error::CanvasSaveFailed, MDBX_ENV_DEFAULTS);
    if (!reopened) {
        // Saved all the same; the next save goes through Save As again.
        MIDORI_LOG_WARN("CanvasSaveAs: {} saved but not reopened", PathUtf8(path));
        return canvas;
    }
    state.file = *reopened;
    return canvas;
}

void CanvasDestroy(Canvas canvas) noexcept {
    ZoneScopedN("CanvasDestroy");
    MIDORI_ASSERT(canvas < kCanvasMax && gAppState.canvases[canvas].id == canvas, "invalid canvas {}", canvas);
    CanvasState& state = gAppState.canvases[canvas];
    if (gAppState.exporting.canvas == canvas) {
        gAppState.exporting = {};
    }
    std::erase_if(gAppState.exportQueue, [canvas](const ExportJob& job) { return job.canvas == canvas; });
    if (const CanvasView dragView = gAppState.exportZoneDrag.view;
        dragView != kCanvasViewInvalid && gAppState.canvasViews[dragView].canvas == canvas) {
        gAppState.exportZoneDrag = {};
    }
    if (const CanvasView dragView = gAppState.rulerDrag.view;
        dragView != kCanvasViewInvalid && gAppState.canvasViews[dragView].canvas == canvas) {
        gAppState.rulerDrag = {};
    }
    // Its jobs use its envs; after them, its slots either have no copy recorded yet, or finish on the GPU orphaned.
    JobsWaitIdle();
    TileJobsFinish();
    for (auto* slots : {&gAppState.transfers.uploads, &gAppState.transfers.downloads}) {
        for (TileSlot& slot : *slots) {
            if (slot.canvas == canvas) {
                slot.state = slot.state == TileSlotState::Gpu ? TileSlotState::Gpu : TileSlotState::Free;
                slot.canvas = kCanvasInvalid;
            }
        }
    }
    for (const TileState& tile : state.tiles) {
        if (tile.cell != kTileAtlasCellInvalid) {
            TileAtlasCellFree(tile.cell);
        }
    }
    // Ops still waiting on its cells write them before anything that takes them again, see HistoryPoolState.
    HistoryCanvasClear(state);
    gCacheQoiBytes[canvas].store(0, std::memory_order_relaxed);
    CanvasFileClose(state.file);
    CacheClose(state.cache);
    // Only a crash leaves autosaves behind.
    CanvasBackupRemove(state.backup);
    CanvasBackupRemove(state.recovered);
    // In place: a CanvasState is too large for a temporary on the stack.
    std::destroy_at(&state);
    std::construct_at(&state);
}

bool CanvasTilesStream() noexcept {
    ZoneScopedN("CanvasTilesStream");
    TileJobsFinish();
    TileSlotsAdvance();
    std::uint32_t mipBudget = kMipBuildsPerUpdate;
    std::uint32_t compositeBudget = kCompositesPerUpdate;
    std::uint32_t mergeBudget = kMergesPerUpdate;
    // Schedule mip builds for newly composited root mip-0 tiles BEFORE TileUploadsPlace so their tiny mip-1..3
    // pyramids are queued (and their root mip-0 source protected) before Action uploads can evict them.
    for (CanvasState& canvas : gAppState.canvases) {
        if (canvas.id != kCanvasInvalid) {
            TileMipsSchedule(canvas, mipBudget);
        }
    }
    TileUploadsPlace();
    for (CanvasState& canvas : gAppState.canvases) {
        if (canvas.id != kCanvasInvalid) {
            // First: they want the layer tiles they need, which the loads then stream in.
            TileCompositesSchedule(canvas, compositeBudget);
            TileMergesSchedule(canvas, mergeBudget);
            TileCachesSchedule(canvas);
            TileLoadsSchedule(canvas);
        }
    }
    TileAtlasRelieve();
    {
        static bool plotConfigured = false;
        if (!plotConfigured) {
            TracyPlotConfig("Tile VRAM", tracy::PlotFormatType::Memory, false, true, 0);
            TracyPlotConfig("Tile Disk (QOI)", tracy::PlotFormatType::Memory, false, true, 0);
            TracyPlotConfig("History VRAM", tracy::PlotFormatType::Memory, false, true, 0);
            TracyPlotConfig("History Disk (QOI)", tracy::PlotFormatType::Memory, false, true, 0);
            plotConfigured = true;
        }
        std::uint64_t vramBlocks = 0;
        const std::uint32_t pageEnd = std::uint32_t{gAppState.atlas.count} * kTileAtlasPages;
        for (std::uint32_t p = 0; p < pageEnd; ++p) {
            vramBlocks += static_cast<std::uint64_t>(std::popcount(gAppState.atlas.used[p]));
        }
        std::uint64_t selPages = 0;
        const std::uint32_t selChunkEnd = std::uint32_t{gAppState.selectionAtlas.count} * kSelectionAtlasChunks;
        for (std::uint32_t c = 0; c < selChunkEnd; ++c) {
            selPages += static_cast<std::uint64_t>(std::popcount(gAppState.selectionAtlas.used[c]));
        }
        constexpr std::uint64_t kColorBlockBytes = std::uint64_t{kTileAtlasBlockSize} * kTileAtlasBlockSize * 4ull;
        constexpr std::uint64_t kSelectionPageBytes = std::uint64_t{kTileSize} * kTileSize;
        const std::int64_t vramBytes =
            static_cast<std::int64_t>((vramBlocks * kColorBlockBytes) + (selPages * kSelectionPageBytes));
        TracyPlot("Tile VRAM", vramBytes);
        TracyPlot("Tile Disk (QOI)", static_cast<std::int64_t>(CacheQoiBytesTotal()));
        const HistoryPoolState& hpool = gAppState.historyPool;
        const std::uint64_t histSlotsUsed =
            hpool.slotCapacity >= hpool.freeSlots.size()
                ? static_cast<std::uint64_t>(hpool.slotCapacity - hpool.freeSlots.size())
                : 0ull;
        TracyPlot("History VRAM", static_cast<std::int64_t>(histSlotsUsed * kHistoryBlockBytes));
        TracyPlot("History Disk (QOI)", static_cast<std::int64_t>(hpool.diskQoiBytes));
    }
    return mipBudget == 0 || compositeBudget == 0 || mergeBudget == 0;
}

void CanvasTilePoolClear() noexcept {
    ZoneScopedN("CanvasTilePoolClear");
    std::uint32_t evicted = 0;
    for (CanvasState& canvas : gAppState.canvases) {
        if (canvas.id == kCanvasInvalid) {
            continue;
        }
        const std::vector<TileKey>& mipBuilds = canvas.mipBuilds;
        const std::vector<HistoryOp>& ops = gAppState.historyPool.ops;
        for (TileState& tile : canvas.tiles) {
            if (!HasAnyFlag(tile.flags, TileFlags::Loaded) || tile.cell == kTileAtlasCellInvalid
                || TileAtlasCellIsConstant(tile.cell)
                || !(TilePersisted(tile.flags) || HasAnyFlag(tile.flags, TileFlags::Composite))
                || tile.transfer != TileTransfer::None) {
                continue;
            }
            if (gAppState.stroke.canvas == canvas.id && StrokeHasTile(gAppState.stroke, canvas.id, tile.key)) {
                continue;
            }
            if (!mipBuilds.empty() && std::ranges::find(mipBuilds, tile.key) != mipBuilds.end()) {
                continue;
            }
            if (!ops.empty() && std::ranges::binary_search(ops, tile.cell, {}, &HistoryOp::cell)) {
                continue;
            }
            TileEvict(tile);
            ++evicted;
        }
    }
    MIDORI_LOG_INFO("CanvasTilePoolClear: evicted {} tiles from VRAM", evicted);
}

void CanvasCacheClear() noexcept {
    ZoneScopedN("CanvasCacheClear");
    JobsWaitIdle();
    TileJobsFinish();
    for (CanvasState& canvas : gAppState.canvases) {
        if (canvas.id == kCanvasInvalid || !canvas.cache.env) {
            continue;
        }
        bool hasEvictedOnly = false;
        for (const TileState& tile : canvas.tiles) {
            if (tile.cell == kTileAtlasCellInvalid && HasAnyFlag(tile.flags, TileFlags::CachedDisk)
                && !(HasAnyFlag(tile.flags, TileFlags::Saved) && !HasAnyFlag(tile.flags, TileFlags::Modified))) {
                hasEvictedOnly = true;
                break;
            }
        }
        if (hasEvictedOnly) {
            // Keep the cache file intact for evicted-only modified tiles; only drop CachedDisk on resident tiles.
            for (TileState& tile : canvas.tiles) {
                if (tile.cell != kTileAtlasCellInvalid && HasAnyFlag(tile.flags, TileFlags::CachedDisk)) {
                    tile.flags &= ~TileFlags::CachedDisk;
                    TileAtlasCellSyncPinned(tile);
                }
            }
            MIDORI_LOG_WARN("CanvasCacheClear: canvas {} has evicted modified tiles in cache; cleared resident flags only",
                            canvas.id);
            continue;
        }
        CacheClose(canvas.cache);
        canvas.cache = CacheOpen(canvas.id);
        gCacheQoiBytes[canvas.id].store(0, std::memory_order_relaxed);
        for (TileState& tile : canvas.tiles) {
            if (HasAnyFlag(tile.flags, TileFlags::CachedDisk)) {
                tile.flags &= ~TileFlags::CachedDisk;
                TileAtlasCellSyncPinned(tile);
            }
        }
        MIDORI_LOG_INFO("CanvasCacheClear: cleared disk cache for canvas {}", canvas.id);
    }
}

CanvasCacheStats CanvasCacheStatsGet() noexcept {
    std::uint64_t diskTotal = 0;
    std::error_code ec;
    for (const CanvasState& canvas : gAppState.canvases) {
        if (canvas.id == kCanvasInvalid || !canvas.cache.env) {
            continue;
        }
        const std::uint64_t sz = std::filesystem::file_size(EnvPath(canvas.cache.env), ec);
        if (!ec) {
            diskTotal += sz;
        }
    }
    return CanvasCacheStats{
        .qoiBytes = CacheQoiBytesTotal(),
        .diskBytes = diskTotal,
    };
}

Result<void> CanvasTilesGet(const CanvasState& canvas, std::span<const TileKey> keys,
                            std::span<std::byte> pixels) noexcept {
    ZoneScopedN("CanvasTilesGet");
    const std::size_t tileBytes = TileBytes(canvas.pixelFormat);
    MIDORI_ASSERT(pixels.size() == keys.size() * tileBytes, "{} bytes for {} tiles", pixels.size(), keys.size());
    std::ranges::fill(pixels, std::byte{0});
    // Each source gathers its tiles back to back, then they go where `keys` has them.
    std::vector<TileAtlasCell> cells;
    std::vector<std::size_t> downloaded;
    std::vector<TileKey> cachedKeys;
    std::vector<std::size_t> cached;
    std::vector<TileKey> cachedSelKeys;
    std::vector<std::size_t> cachedSel;
    std::vector<TileKey> savedKeys;
    std::vector<std::size_t> saved;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto found = canvas.tileIndices.find(keys[i]);
        if (found == canvas.tileIndices.end()) {
            continue;
        }
        const TileState& tile = canvas.tiles[found->second];
        if (tile.cell != kTileAtlasCellInvalid && HasAnyFlag(tile.flags, TileFlags::Loaded)) {
            cells.push_back(tile.cell);
            downloaded.push_back(i);
        } else if (HasAnyFlag(tile.flags, TileFlags::CachedDisk)) {
            if (TileKeyLayer(tile.key) == canvas.selection && TileKeyMip(tile.key) == 0) {
                cachedSelKeys.push_back(tile.key);
                cachedSel.push_back(i);
            } else {
                cachedKeys.push_back(tile.key);
                cached.push_back(i);
            }
        } else if (HasAnyFlag(tile.flags, TileFlags::Saved)) {
            savedKeys.push_back(tile.key);
            saved.push_back(i);
        }
    }
    std::vector<std::byte> gathered;
    const auto scatter = [&](std::span<const std::size_t> at) {
        for (std::size_t j = 0; j < at.size(); ++j) {
            std::memcpy(pixels.data() + (at[j] * tileBytes), gathered.data() + (j * tileBytes), tileBytes);
        }
    };
    // Only these wait for the GPU.
    if (!cells.empty()) {
        gathered.resize(cells.size() * tileBytes);
        if (const auto res = GraphicsTilesDownload(cells, gathered); !res) {
            return std::unexpected(res.error());
        }
        scatter(downloaded);
    }
    gathered.resize(cachedKeys.size() * tileBytes);
    if (const auto res = TilesRead(canvas.cache, canvas.pixelFormat, cachedKeys, gathered); !res) {
        return std::unexpected(res.error());
    }
    scatter(cached);
    if (!cachedSelKeys.empty()) {
        const std::size_t selBytes = TileBytes(PixelFormat::R8);
        gathered.resize(cachedSelKeys.size() * selBytes);
        if (const auto res = TilesRead(canvas.cache, PixelFormat::R8, cachedSelKeys, gathered); !res) {
            return std::unexpected(res.error());
        }
        for (std::size_t j = 0; j < cachedSel.size(); ++j) {
            std::byte* dst = pixels.data() + (cachedSel[j] * tileBytes);
            const std::byte* src = gathered.data() + (j * selBytes);
            for (std::size_t t = 0; t < std::size_t{kTileSize} * kTileSize; ++t) {
                const std::byte v = src[t];
                dst[(t * 4) + 0] = v;
                dst[(t * 4) + 1] = v;
                dst[(t * 4) + 2] = v;
                dst[(t * 4) + 3] = v;
            }
        }
    }
    gathered.resize(savedKeys.size() * tileBytes);
    if (const auto res = TilesRead(canvas.file, canvas.pixelFormat, savedKeys, gathered); !res) {
        return std::unexpected(res.error());
    }
    scatter(saved);
    return {};
}

CanvasFileSize CanvasFileSizeGet(const CanvasFile& file) noexcept {
    MDBX_envinfo info{};
    if (!file.env || mdbx_env_info_ex(file.env, nullptr, &info, sizeof(info)) != MDBX_SUCCESS) {
        return {};
    }
    return CanvasFileSize{
        .file = info.mi_geo.current,
        .used = (info.mi_last_pgno + 1) * std::uint64_t{info.mi_dxb_pagesize},
    };
}

Result<void> CanvasJobExecute(Job& job) noexcept {
    ZoneScopedN("CanvasJobExecute");
    const std::span<const TileKey> key(&job.key, 1);
    const std::span<std::byte> pixels(job.pixels, TileBytes(job.format));
    if (job.type == JobType::TileRead) {
        return TilesRead(job.file, job.format, key, pixels);
    }
    job.empty = TileKeyMip(job.key) == 0 && TileEmpty(job.format, job.pixels);
    return job.empty ? Result<void>{} : TilesWrite(job.file, job.format, key, pixels, job.canvas);
}

} // namespace Midori
