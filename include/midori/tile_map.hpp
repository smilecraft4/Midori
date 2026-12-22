#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Midori {

// Flat open-addressed hash table mapping TileKey (uint64_t) -> uint32_t tile index.
// - Single contiguous array of 16-byte {key, value} entries (4 entries per 64-byte cache line).
// - Zero per-entry heap allocations (replaces std::unordered_map<TileKey, uint32_t>).
// - Tombstone-free backward-shift deletion so heavy tile eviction/insertion never degrades probe chains.
// - Sentinel empty key is ~uint64_t{0} (layer == 0xFFF == kLayerInvalid, never a valid TileKey).
struct TileIndexEntry {
    std::uint64_t first;  // TileKey (named `first`/`second` for drop-in iterator compatibility)
    std::uint32_t second; // index into CanvasState::tiles
    std::uint32_t pad_;
};
static_assert(sizeof(TileIndexEntry) == 16);

struct TileIndexMap {
    static constexpr std::uint64_t kEmptyKey = ~std::uint64_t{0};

    std::vector<TileIndexEntry> entries;
    std::size_t count{0};
    std::uint32_t mask{0};
    std::uint32_t shift{64};

    [[nodiscard]] std::size_t size() const noexcept { return count; }
    [[nodiscard]] bool empty() const noexcept { return count == 0; }

    [[nodiscard]] TileIndexEntry* end() noexcept { return nullptr; }
    [[nodiscard]] const TileIndexEntry* end() const noexcept { return nullptr; }

    [[nodiscard]] static std::uint32_t Hash(std::uint64_t key, std::uint32_t shiftBits) noexcept {
        // Fibonacci / Knuth 64-bit multiplicative hash: 1 mul + 1 shift.
        return static_cast<std::uint32_t>((key * 0x9E3779B97F4A7C15ULL) >> shiftBits);
    }

    void Rehash(std::size_t newCap) noexcept {
        const std::size_t cap = std::bit_ceil(std::max<std::size_t>(newCap, 16));
        const std::uint32_t newMask = static_cast<std::uint32_t>(cap - 1);
        const std::uint32_t newShift = 64u - static_cast<std::uint32_t>(std::countr_zero(cap));
        std::vector<TileIndexEntry> next(cap, TileIndexEntry{.first = kEmptyKey, .second = 0, .pad_ = 0});
        for (const TileIndexEntry& e : entries) {
            if (e.first == kEmptyKey) {
                continue;
            }
            std::uint32_t slot = Hash(e.first, newShift);
            while (next[slot].first != kEmptyKey) {
                slot = (slot + 1u) & newMask;
            }
            next[slot] = e;
        }
        entries = std::move(next);
        mask = newMask;
        shift = newShift;
    }

    void reserve(std::size_t expected) noexcept {
        // Keep load factor <= 70%: need cap >= expected * 10 / 7.
        const std::size_t needed = ((expected * 10) / 7) + 1;
        if (needed > entries.size()) {
            Rehash(needed);
        }
    }

    void clear() noexcept {
        for (TileIndexEntry& e : entries) {
            e.first = kEmptyKey;
        }
        count = 0;
    }

    [[nodiscard]] TileIndexEntry* find(std::uint64_t key) noexcept {
        if (count == 0 || key == kEmptyKey) {
            return nullptr;
        }
        std::uint32_t slot = Hash(key, shift);
        for (;;) {
            TileIndexEntry& e = entries[slot];
            if (e.first == key) {
                return &e;
            }
            if (e.first == kEmptyKey) {
                return nullptr;
            }
            slot = (slot + 1u) & mask;
        }
    }

    [[nodiscard]] const TileIndexEntry* find(std::uint64_t key) const noexcept {
        if (count == 0 || key == kEmptyKey) {
            return nullptr;
        }
        std::uint32_t slot = Hash(key, shift);
        for (;;) {
            const TileIndexEntry& e = entries[slot];
            if (e.first == key) {
                return &e;
            }
            if (e.first == kEmptyKey) {
                return nullptr;
            }
            slot = (slot + 1u) & mask;
        }
    }

    [[nodiscard]] bool contains(std::uint64_t key) const noexcept { return find(key) != nullptr; }

    std::pair<TileIndexEntry*, bool> emplace(std::uint64_t key, std::uint32_t value) noexcept {
        if ((count + 1) * 10 >= entries.size() * 7) {
            Rehash(std::max<std::size_t>(entries.size() * 2, 16));
        }
        std::uint32_t slot = Hash(key, shift);
        for (;;) {
            TileIndexEntry& e = entries[slot];
            if (e.first == kEmptyKey) {
                e.first = key;
                e.second = value;
                ++count;
                return {&e, true};
            }
            if (e.first == key) {
                return {&e, false};
            }
            slot = (slot + 1u) & mask;
        }
    }

    std::uint32_t& operator[](std::uint64_t key) noexcept {
        auto [entry, inserted] = emplace(key, 0u);
        return entry->second;
    }

    void erase(TileIndexEntry* entry) noexcept {
        if (!entry || count == 0) {
            return;
        }
        std::uint32_t hole = static_cast<std::uint32_t>(entry - entries.data());
        std::uint32_t curr = (hole + 1u) & mask;
        while (entries[curr].first != kEmptyKey) {
            const std::uint32_t ideal = Hash(entries[curr].first, shift);
            if (((hole - ideal) & mask) < ((curr - ideal) & mask)) {
                entries[hole] = entries[curr];
                hole = curr;
            }
            curr = (curr + 1u) & mask;
        }
        entries[hole].first = kEmptyKey;
        --count;
    }

    std::size_t erase(std::uint64_t key) noexcept {
        TileIndexEntry* entry = find(key);
        if (!entry) {
            return 0;
        }
        erase(entry);
        return 1;
    }
};

} // namespace Midori
