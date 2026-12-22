#include "midori/arena.hpp"

#include "midori/log.hpp"

#include <algorithm>
#include <cstdlib>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace Midori {

Arena gFrameArena{};

namespace {

[[nodiscard]] std::size_t AlignUp(std::size_t value, std::size_t align) noexcept {
    return (value + (align - 1)) & ~(align - 1);
}

struct ThreadArenaHolder {
    Arena arena{};

    ThreadArenaHolder() noexcept {
        if (!ArenaInit(arena, kArenaDefaultReserve)) {
            MIDORI_LOG_ERROR("ArenaThreadScratch: ArenaInit failed");
        }
    }

    ~ThreadArenaHolder() noexcept {
        ArenaDestroy(arena);
    }
};

} // namespace

bool ArenaInit(Arena& arena, std::size_t reserveBytes) noexcept {
    if (arena.base != nullptr) {
        return true;
    }
    const std::size_t reserve = AlignUp(std::max(reserveBytes, kArenaCommitStep), kArenaCommitStep);
#if defined(_WIN32)
    void* mem = VirtualAlloc(nullptr, reserve, MEM_RESERVE, PAGE_READWRITE);
    if (!mem) {
        return false;
    }
    arena.base = static_cast<std::byte*>(mem);
    arena.reserved = reserve;
    arena.committed = 0;
    arena.used = 0;
    return true;
#else
    void* mem = std::malloc(reserve);
    if (!mem) {
        return false;
    }
    arena.base = static_cast<std::byte*>(mem);
    arena.reserved = reserve;
    arena.committed = reserve;
    arena.used = 0;
    return true;
#endif
}

void ArenaDestroy(Arena& arena) noexcept {
    if (!arena.base) {
        return;
    }
#if defined(_WIN32)
    VirtualFree(arena.base, 0, MEM_RELEASE);
#else
    std::free(arena.base);
#endif
    arena = {};
}

void ArenaReset(Arena& arena) noexcept {
    arena.used = 0;
}

std::byte* ArenaPushBytes(Arena& arena, std::size_t size, std::size_t align) noexcept {
    if (size == 0) {
        return arena.base ? arena.base + arena.used : nullptr;
    }
    if (!arena.base && !ArenaInit(arena)) {
        return nullptr;
    }
    const std::size_t aligned = AlignUp(arena.used, std::max<std::size_t>(align, 1));
    if (aligned > arena.reserved || size > arena.reserved - aligned) {
        MIDORI_LOG_ERROR("Arena exhausted: requested {} bytes at {} / {}", size, aligned, arena.reserved);
        return nullptr;
    }
    const std::size_t nextUsed = aligned + size;
    if (nextUsed > arena.committed) {
        const std::size_t targetCommit = std::min(arena.reserved, AlignUp(nextUsed, kArenaCommitStep));
#if defined(_WIN32)
        if (!VirtualAlloc(arena.base + arena.committed, targetCommit - arena.committed, MEM_COMMIT, PAGE_READWRITE)) {
            MIDORI_LOG_ERROR("Arena VirtualAlloc commit failed ({} bytes)", targetCommit - arena.committed);
            return nullptr;
        }
#endif
        arena.committed = targetCommit;
    }
    arena.used = nextUsed;
    return arena.base + aligned;
}

std::byte* ArenaPushBytesZero(Arena& arena, std::size_t size, std::size_t align) noexcept {
    std::byte* ptr = ArenaPushBytes(arena, size, align);
    if (ptr && size > 0) {
        std::memset(ptr, 0, size);
    }
    return ptr;
}

Arena& ArenaThreadScratch() noexcept {
    thread_local ThreadArenaHolder holder{};
    return holder.arena;
}

} // namespace Midori
