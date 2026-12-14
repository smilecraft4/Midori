#pragma once

#include "midori/platform.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace Midori {

// Default resolution when adding a new export zone from the panel or action.
constexpr std::uint32_t kExportZoneWidthDefault = 1920;
constexpr std::uint32_t kExportZoneHeightDefault = 1080;

// A rectangular region on a canvas exported 1:1 (canvas texels) to a PNG file at `path`, akin to a document or
// artboard. Stored in the canvas file under CanvasFileMeta::ExportZones; stays out of undo history.
struct ExportZone {
    std::filesystem::path path; // relative paths resolve against the canvas file's folder
    std::int64_t x{};           // top-left corner in canvas texels
    std::int64_t y{};
    std::uint32_t width{kExportZoneWidthDefault};
    std::uint32_t height{kExportZoneHeightDefault};
    std::uint32_t id{};    // per-canvas stable id, never 0
    bool background{true}; // composite over the canvas's background color
    bool selected{};       // runtime selection in the panel and on canvas (not saved)
};

enum struct ExportZoneDragMode : std::uint8_t {
    None,
    Create,
    Move,
    Resize,
};

struct ExportZoneHit {
    std::uint32_t id{};    // 0 when no zone was hit
    ExportZoneDragMode mode{};
    std::int8_t handleX{}; // -1, 0 or 1 for Resize
    std::int8_t handleY{};
};

// Binary serialization for CanvasFileMeta::ExportZones.
[[nodiscard]] std::vector<std::byte> ExportZonesSerialize(std::span<const ExportZone> zones) noexcept;
// False when `data` is malformed. Assigns sequential ids starting at 1.
[[nodiscard]] bool ExportZonesDeserialize(std::span<const std::byte> data, std::vector<ExportZone>& zones) noexcept;

// Resolves `zonePath` relative to `canvasPath`'s folder when relative and `canvasPath` is non-empty.
[[nodiscard]] std::filesystem::path ExportZoneResolvePath(const std::filesystem::path& zonePath,
                                                          const std::filesystem::path& canvasPath) noexcept;

// The output path's filename in UTF-8, or empty when `zone.path` is empty.
[[nodiscard]] std::string ExportZoneFileName(const ExportZone& zone) noexcept;

[[nodiscard]] ExportZone* ExportZoneFind(std::vector<ExportZone>& zones, std::uint32_t id) noexcept;
[[nodiscard]] const ExportZone* ExportZoneFind(std::span<const ExportZone> zones, std::uint32_t id) noexcept;

// Hit-tests handles of selected zones first (within `reach` canvas units), then zone interiors (front to back, with
// selected zones checked before unselected ones).
[[nodiscard]] ExportZoneHit ExportZoneHitTest(std::span<const ExportZone> zones, double x, double y,
                                              double reach) noexcept;

// Resizes `start` by dragging handle (`handleX`, `handleY`) to `(pointX, pointY)` in canvas units.
// Keeps the opposite corner/edge fixed, rounds to integer texels, clamps to [1, kPlatformImageSideMax], and preserves
// aspect ratio when `keepRatio` is true on a corner handle.
[[nodiscard]] ExportZone ExportZoneResize(const ExportZone& start, std::int8_t handleX, std::int8_t handleY,
                                          double pointX, double pointY, bool keepRatio) noexcept;

// Builds a clamped integer box from two canvas points. False when the resulting box has zero width or height.
[[nodiscard]] bool ExportZoneFromPoints(double ax, double ay, double bx, double by, std::int64_t& x, std::int64_t& y,
                                        std::uint32_t& width, std::uint32_t& height) noexcept;

} // namespace Midori
