#include "midori/export_zone.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <ranges>
#include <type_traits>

namespace Midori {

namespace {

constexpr std::uint8_t kExportZoneFlagBackground = 1u << 0;

// One record per export zone in CanvasFileMeta::ExportZones, followed by `pathBytes` bytes of UTF-8 path.
struct ExportZoneFileEntry {
    std::int64_t x;
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pathBytes;
    std::uint8_t flags;
    std::array<std::uint8_t, 3> reserved;
};
static_assert(std::is_trivially_copyable_v<ExportZoneFileEntry>);
static_assert(sizeof(ExportZoneFileEntry) == 32);

[[nodiscard]] double HandleCoord(std::int64_t origin, std::uint32_t size, std::int8_t handle) noexcept {
    const double start = static_cast<double>(origin);
    const double extent = static_cast<double>(size);
    return start + ((static_cast<double>(handle) + 1.0) * 0.5 * extent);
}

} // namespace

std::vector<std::byte> ExportZonesSerialize(std::span<const ExportZone> zones) noexcept {
    std::vector<std::byte> out;
    std::size_t total = 0;
    std::vector<std::string> paths;
    paths.reserve(zones.size());
    for (const ExportZone& zone : zones) {
        paths.push_back(PathUtf8(zone.path));
        total += sizeof(ExportZoneFileEntry) + paths.back().size();
    }
    out.resize(total);
    std::size_t offset = 0;
    for (std::size_t i = 0; i < zones.size(); ++i) {
        const ExportZone& zone = zones[i];
        const std::string& utf8 = paths[i];
        const ExportZoneFileEntry entry{
            .x = zone.x,
            .y = zone.y,
            .width = std::clamp(zone.width, std::uint32_t{1}, kPlatformImageSideMax),
            .height = std::clamp(zone.height, std::uint32_t{1}, kPlatformImageSideMax),
            .pathBytes = static_cast<std::uint32_t>(utf8.size()),
            .flags = zone.background ? kExportZoneFlagBackground : std::uint8_t{0},
            .reserved = {},
        };
        std::memcpy(out.data() + offset, &entry, sizeof(entry));
        offset += sizeof(entry);
        if (!utf8.empty()) {
            std::memcpy(out.data() + offset, utf8.data(), utf8.size());
            offset += utf8.size();
        }
    }
    return out;
}

bool ExportZonesDeserialize(std::span<const std::byte> data, std::vector<ExportZone>& zones) noexcept {
    std::vector<ExportZone> parsed;
    std::size_t offset = 0;
    std::uint32_t nextId = 1;
    while (offset < data.size()) {
        if (data.size() - offset < sizeof(ExportZoneFileEntry)) {
            return false;
        }
        ExportZoneFileEntry entry{};
        std::memcpy(&entry, data.data() + offset, sizeof(entry));
        offset += sizeof(entry);
        if (entry.width == 0 || entry.width > kPlatformImageSideMax || entry.height == 0
            || entry.height > kPlatformImageSideMax) {
            return false;
        }
        if (data.size() - offset < entry.pathBytes) {
            return false;
        }
        std::filesystem::path path;
        if (entry.pathBytes > 0) {
            const auto* chars = reinterpret_cast<const char8_t*>(data.data() + offset);
            path = std::filesystem::path(std::u8string(chars, chars + entry.pathBytes));
            offset += entry.pathBytes;
        }
        parsed.push_back(ExportZone{
            .path = std::move(path),
            .x = entry.x,
            .y = entry.y,
            .width = entry.width,
            .height = entry.height,
            .id = nextId++,
            .background = (entry.flags & kExportZoneFlagBackground) != 0,
            .selected = false,
        });
    }
    zones = std::move(parsed);
    return true;
}

std::filesystem::path ExportZoneResolvePath(const std::filesystem::path& zonePath,
                                            const std::filesystem::path& canvasPath) noexcept {
    if (zonePath.empty() || zonePath.is_absolute() || canvasPath.empty()) {
        return zonePath;
    }
    return canvasPath.parent_path() / zonePath;
}

std::string ExportZoneFileName(const ExportZone& zone) noexcept {
    if (zone.path.empty()) {
        return {};
    }
    const std::filesystem::path name = zone.path.filename();
    return PathUtf8(name.empty() ? zone.path : name);
}

ExportZone* ExportZoneFind(std::vector<ExportZone>& zones, std::uint32_t id) noexcept {
    const auto found = std::ranges::find(zones, id, &ExportZone::id);
    return found == zones.end() ? nullptr : &*found;
}

const ExportZone* ExportZoneFind(std::span<const ExportZone> zones, std::uint32_t id) noexcept {
    const auto found = std::ranges::find(zones, id, &ExportZone::id);
    return found == zones.end() ? nullptr : &*found;
}

ExportZoneHit ExportZoneHitTest(std::span<const ExportZone> zones, double x, double y, double reach) noexcept {
    // Handles of selected zones first, front to back.
    for (std::size_t i = zones.size(); i > 0; --i) {
        const ExportZone& zone = zones[i - 1];
        if (!zone.selected) {
            continue;
        }
        for (std::int8_t hy = -1; hy <= 1; ++hy) {
            for (std::int8_t hx = -1; hx <= 1; ++hx) {
                if (hx == 0 && hy == 0) {
                    continue;
                }
                const double px = HandleCoord(zone.x, zone.width, hx);
                const double py = HandleCoord(zone.y, zone.height, hy);
                if (std::hypot(x - px, y - py) <= reach) {
                    return ExportZoneHit{
                        .id = zone.id, .mode = ExportZoneDragMode::Resize, .handleX = hx, .handleY = hy};
                }
            }
        }
    }
    // Interiors: selected zones first, then unselected, front to back.
    for (const bool wantSelected : {true, false}) {
        for (std::size_t i = zones.size(); i > 0; --i) {
            const ExportZone& zone = zones[i - 1];
            if (zone.selected != wantSelected) {
                continue;
            }
            const double left = static_cast<double>(zone.x);
            const double top = static_cast<double>(zone.y);
            const double right = left + static_cast<double>(zone.width);
            const double bottom = top + static_cast<double>(zone.height);
            if (x >= left && x <= right && y >= top && y <= bottom) {
                return ExportZoneHit{.id = zone.id, .mode = ExportZoneDragMode::Move, .handleX = 0, .handleY = 0};
            }
        }
    }
    return {};
}

ExportZone ExportZoneResize(const ExportZone& start, std::int8_t handleX, std::int8_t handleY, double pointX,
                            double pointY, bool keepRatio) noexcept {
    ExportZone out = start;
    std::int64_t left = start.x;
    std::int64_t top = start.y;
    std::int64_t right = start.x + static_cast<std::int64_t>(start.width);
    std::int64_t bottom = start.y + static_cast<std::int64_t>(start.height);
    constexpr auto kMaxSide = static_cast<std::int64_t>(kPlatformImageSideMax);

    if (keepRatio && handleX != 0 && handleY != 0) {
        const double rawW =
            handleX > 0 ? pointX - static_cast<double>(left) : static_cast<double>(right) - pointX;
        const double rawH =
            handleY > 0 ? pointY - static_cast<double>(top) : static_cast<double>(bottom) - pointY;
        const double origW = static_cast<double>(start.width);
        const double origH = static_cast<double>(start.height);
        const double scaleMax = std::min(static_cast<double>(kPlatformImageSideMax) / origW,
                                         static_cast<double>(kPlatformImageSideMax) / origH);
        const double scaleMin = std::max(1.0 / origW, 1.0 / origH);
        const double scale = std::clamp(std::max(rawW / origW, rawH / origH), scaleMin, scaleMax);
        const auto newW = std::clamp(static_cast<std::int64_t>(std::llround(origW * scale)), std::int64_t{1}, kMaxSide);
        const auto newH = std::clamp(static_cast<std::int64_t>(std::llround(origH * scale)), std::int64_t{1}, kMaxSide);
        if (handleX > 0) {
            right = left + newW;
        } else {
            left = right - newW;
        }
        if (handleY > 0) {
            bottom = top + newH;
        } else {
            top = bottom - newH;
        }
    } else {
        if (handleX > 0) {
            right = std::clamp(static_cast<std::int64_t>(std::llround(pointX)), left + 1, left + kMaxSide);
        } else if (handleX < 0) {
            left = std::clamp(static_cast<std::int64_t>(std::llround(pointX)), right - kMaxSide, right - 1);
        }
        if (handleY > 0) {
            bottom = std::clamp(static_cast<std::int64_t>(std::llround(pointY)), top + 1, top + kMaxSide);
        } else if (handleY < 0) {
            top = std::clamp(static_cast<std::int64_t>(std::llround(pointY)), bottom - kMaxSide, bottom - 1);
        }
    }
    out.x = left;
    out.y = top;
    out.width = static_cast<std::uint32_t>(right - left);
    out.height = static_cast<std::uint32_t>(bottom - top);
    return out;
}

bool ExportZoneFromPoints(double ax, double ay, double bx, double by, std::int64_t& x, std::int64_t& y,
                          std::uint32_t& width, std::uint32_t& height) noexcept {
    const auto x0 = static_cast<std::int64_t>(std::llround(std::min(ax, bx)));
    const auto x1 = static_cast<std::int64_t>(std::llround(std::max(ax, bx)));
    const auto y0 = static_cast<std::int64_t>(std::llround(std::min(ay, by)));
    const auto y1 = static_cast<std::int64_t>(std::llround(std::max(ay, by)));
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    constexpr auto kMaxSide = static_cast<std::int64_t>(kPlatformImageSideMax);
    const std::int64_t clampedW = std::min(x1 - x0, kMaxSide);
    const std::int64_t clampedH = std::min(y1 - y0, kMaxSide);
    x = bx < ax ? x1 - clampedW : x0;
    y = by < ay ? y1 - clampedH : y0;
    width = static_cast<std::uint32_t>(clampedW);
    height = static_cast<std::uint32_t>(clampedH);
    return true;
}

} // namespace Midori
