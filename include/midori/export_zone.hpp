#pragma once

#include "midori/color.hpp"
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
constexpr float kExportZonePpiDefault = 96.0f;
constexpr float kExportZonePpiMin = 1.0f;
constexpr float kExportZonePpiMax = 2400.0f;

enum struct ExportZoneUnit : std::uint8_t {
    Px = 0,
    Mm = 1,
    Cm = 2,
    In = 3,
};

struct ExportZoneInsets {
    float top{};
    float right{};
    float bottom{};
    float left{};

    [[nodiscard]] bool Empty() const noexcept {
        return top <= 0.0f && right <= 0.0f && bottom <= 0.0f && left <= 0.0f;
    }
};

// An inner guide rectangle inset inward from the export zone's trim/finish box (e.g., safe space, inner frame /
// kihon-waku, binding gutter).
struct ExportZoneGuide {
    std::string name;
    ExportZoneInsets insets{}; // in canvas pixels on ExportZone; in `preset.unit` on ExportZonePreset
    Color::Srgb color{.r = 0.25f, .g = 0.72f, .b = 0.95f, .a = 0.85f};
    bool visible{true};
    bool dashed{true};
};

// A named page/format specification (built-in or user-defined). Dimensions, bleed and guide insets are stored in
// `unit` and converted to canvas pixels via `ppi` when applied to an ExportZone.
struct ExportZonePreset {
    std::string name;
    ExportZoneUnit unit{ExportZoneUnit::Px};
    float width{static_cast<float>(kExportZoneWidthDefault)};
    float height{static_cast<float>(kExportZoneHeightDefault)};
    float ppi{kExportZonePpiDefault};
    ExportZoneInsets bleed{};
    std::vector<ExportZoneGuide> guides;
    bool builtIn{false};
};

// A rectangular region on a canvas exported 1:1 (canvas texels) to a PNG file at `path`, akin to a document or
// artboard. `(x, y, width, height)` is the trim/finish box; `bleed` extends outward from it, and `guides` are inset
// inward. Stored in the canvas file under CanvasFileMeta::ExportZones; stays out of undo history.
struct ExportZone {
    std::filesystem::path path; // relative paths resolve against the canvas file's folder
    std::int64_t x{};           // top-left corner of trim box in canvas texels
    std::int64_t y{};
    std::uint32_t width{kExportZoneWidthDefault};
    std::uint32_t height{kExportZoneHeightDefault};
    std::uint32_t id{};    // per-canvas stable id, never 0
    bool background{true}; // composite over the canvas's background color
    bool selected{};       // runtime selection in the panel and on canvas (not saved)
    ExportZoneUnit unit{ExportZoneUnit::Px};
    float ppi{kExportZonePpiDefault};
    bool lockAspectRatio{false};
    bool includeBleedInExport{true};
    ExportZoneInsets bleed{}; // outward from trim box, in canvas pixels
    std::vector<ExportZoneGuide> guides;
};

struct ExportZoneBounds {
    std::int64_t x{};
    std::int64_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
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

// Unit conversion helpers.
[[nodiscard]] float ExportZoneClampPpi(float ppi) noexcept;
[[nodiscard]] double ExportZoneUnitToPx(double value, ExportZoneUnit unit, float ppi) noexcept;
[[nodiscard]] double ExportZonePxToUnit(double px, ExportZoneUnit unit, float ppi) noexcept;

// Final export rectangle in canvas texels (trim box, or trim + outward bleed when `includeBleedInExport` is true).
[[nodiscard]] ExportZoneBounds ExportZoneExportBounds(const ExportZone& zone) noexcept;

// Built-in ISO, manga manuscript and screen presets.
[[nodiscard]] const std::vector<ExportZonePreset>& ExportZoneBuiltInPresets() noexcept;

// Applies a preset's unit, PPI, trim dimensions, bleed and inner guides to `zone` (preserving position, id and path).
void ExportZoneApplyPreset(ExportZone& zone, const ExportZonePreset& preset) noexcept;

// Captures `zone`'s current format, bleed and guides into a custom preset in `zone.unit`.
[[nodiscard]] ExportZonePreset ExportZonePresetFromZone(const ExportZone& zone, std::string name) noexcept;

// Binary serialization for CanvasFileMeta::ExportZones (V2 format; Deserialize also reads V1 files).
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
// aspect ratio when `keepRatio` or `start.lockAspectRatio` is true.
[[nodiscard]] ExportZone ExportZoneResize(const ExportZone& start, std::int8_t handleX, std::int8_t handleY,
                                          double pointX, double pointY, bool keepRatio) noexcept;

// Builds a clamped integer box from two canvas points. False when the resulting box has zero width or height.
[[nodiscard]] bool ExportZoneFromPoints(double ax, double ay, double bx, double by, std::int64_t& x, std::int64_t& y,
                                        std::uint32_t& width, std::uint32_t& height) noexcept;

} // namespace Midori
