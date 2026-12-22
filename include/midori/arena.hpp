#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace Midori {

constexpr std::size_t kArenaDefaultReserve = std::size_t{64} * 1024 * 1024; // 64 MiB virtual address space
constexpr std::size_t kArenaCommitStep = std::size_t{64} * 1024;            // 64 KiB commit granularity

// Linear bump allocator backed by reserved virtual memory committed on demand.
// Plain C-style struct + free functions; no destructors are tracked (POD / trivial types only).
struct Arena {
    std::byte* base{nullptr};
    std::size_t reserved{0};
    std::size_t committed{0};
    std::size_t used{0};
};

// Reserves `reserveBytes` of virtual address space (rounded up to commit granularity).
[[nodiscard]] bool ArenaInit(Arena& arena, std::size_t reserveBytes = kArenaDefaultReserve) noexcept;
// Releases the entire reserved virtual address range back to the OS.
void ArenaDestroy(Arena& arena) noexcept;
// Resets `used` to 0 without decommitting pages (O(1) per-frame / per-job reset).
void ArenaReset(Arena& arena) noexcept;

// Allocates `size` bytes aligned to `align` (power of two). Returns nullptr if out of reserved space or commit fails.
[[nodiscard]] std::byte* ArenaPushBytes(Arena& arena, std::size_t size, std::size_t align = alignof(std::max_align_t)) noexcept;
// Same as ArenaPushBytes, zero-initialized.
[[nodiscard]] std::byte* ArenaPushBytesZero(Arena& arena, std::size_t size, std::size_t align = alignof(std::max_align_t)) noexcept;

template<typename T>
    requires std::is_trivially_destructible_v<T>
[[nodiscard]] std::span<T> ArenaPushArray(Arena& arena, std::size_t count) noexcept {
    if (count == 0) {
        return {};
    }
    std::byte* ptr = ArenaPushBytes(arena, count * sizeof(T), alignof(T));
    return ptr ? std::span<T>(reinterpret_cast<T*>(ptr), count) : std::span<T>{};
}

template<typename T>
    requires std::is_trivially_destructible_v<T>
[[nodiscard]] std::span<T> ArenaPushArrayZero(Arena& arena, std::size_t count) noexcept {
    if (count == 0) {
        return {};
    }
    std::byte* ptr = ArenaPushBytesZero(arena, count * sizeof(T), alignof(T));
    return ptr ? std::span<T>(reinterpret_cast<T*>(ptr), count) : std::span<T>{};
}

[[nodiscard]] inline std::size_t ArenaMark(const Arena& arena) noexcept {
    return arena.used;
}

inline void ArenaRestore(Arena& arena, std::size_t mark) noexcept {
    if (mark <= arena.used) {
        arena.used = mark;
    }
}

// Restores an arena to its saved offset on scope exit.
struct ArenaScope {
    Arena* arena;
    std::size_t mark;

    explicit ArenaScope(Arena& a) noexcept : arena(&a), mark(a.used) {}
    ~ArenaScope() noexcept { ArenaRestore(*arena, mark); }

    ArenaScope(const ArenaScope&) = delete;
    ArenaScope& operator=(const ArenaScope&) = delete;
};

// Main-thread scratch arena, reset at the start of every frame in AppUpdate.
extern Arena gFrameArena;

// Per-thread scratch arena (lazily initialized, destroyed on thread exit). Safe to use from any worker job.
[[nodiscard]] Arena& ArenaThreadScratch() noexcept;

} // namespace Midori
