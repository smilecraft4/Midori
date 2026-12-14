#include "test.hpp"

#include "midori/export_zone.hpp"

#include <array>
#include <filesystem>
#include <vector>

namespace Midori {

void TestExportZone(TestContext& t) noexcept {
    // Round-trip serialization, including UTF-8 paths and background flags.
    const std::vector<ExportZone> original = {
        ExportZone{
            .path = std::filesystem::path(u8"sprites/hero_é.png"),
            .x = -512,
            .y = 256,
            .width = 1920,
            .height = 1080,
            .id = 10,
            .background = true,
            .selected = true,
        },
        ExportZone{
            .path = {},
            .x = 0,
            .y = -100,
            .width = 64,
            .height = 64,
            .id = 42,
            .background = false,
            .selected = false,
        },
    };
    const std::vector<std::byte> encoded = ExportZonesSerialize(original);
    std::vector<ExportZone> decoded;
    MIDORI_CHECK(t, ExportZonesDeserialize(encoded, decoded));
    MIDORI_CHECK(t, decoded.size() == 2);
    if (decoded.size() == 2) {
        MIDORI_CHECK(t, decoded[0].id == 1 && decoded[1].id == 2);
        MIDORI_CHECK(t, decoded[0].x == -512 && decoded[0].y == 256);
        MIDORI_CHECK(t, decoded[0].width == 1920 && decoded[0].height == 1080);
        MIDORI_CHECK(t, decoded[0].background && !decoded[0].selected);
        MIDORI_CHECK(t, decoded[0].path == original[0].path);
        MIDORI_CHECK(t, decoded[1].x == 0 && decoded[1].y == -100);
        MIDORI_CHECK(t, decoded[1].width == 64 && decoded[1].height == 64);
        MIDORI_CHECK(t, !decoded[1].background && decoded[1].path.empty());
    }

    // Truncated buffer fails cleanly without touching `decoded`.
    std::vector<ExportZone> keep = decoded;
    MIDORI_CHECK(t, !ExportZonesDeserialize(std::span<const std::byte>(encoded).first(encoded.size() - 1), keep));
    MIDORI_CHECK(t, keep.size() == 2);

    // Relative paths resolve against the canvas file's folder; absolute and empty stay as-is.
    const std::filesystem::path canvasPath("C:/Art/project.mori");
    MIDORI_CHECK(t, ExportZoneResolvePath("exports/page1.png", canvasPath) == std::filesystem::path("C:/Art/exports/page1.png"));
    MIDORI_CHECK(t, ExportZoneResolvePath("D:/Out/final.png", canvasPath) == std::filesystem::path("D:/Out/final.png"));
    MIDORI_CHECK(t, ExportZoneResolvePath({}, canvasPath).empty());
    MIDORI_CHECK(t, ExportZoneResolvePath("page1.png", {}) == std::filesystem::path("page1.png"));

    // Hit-testing prefers selected zone handles, then selected interiors, then unselected interiors.
    std::vector<ExportZone> zones = {
        ExportZone{.x = 0, .y = 0, .width = 100, .height = 100, .id = 1, .selected = true},
        ExportZone{.x = 50, .y = 50, .width = 100, .height = 100, .id = 2, .selected = false},
    };
    const ExportZoneHit corner = ExportZoneHitTest(zones, 102.0, 99.0, 8.0);
    MIDORI_CHECK(t, corner.id == 1 && corner.mode == ExportZoneDragMode::Resize && corner.handleX == 1
                        && corner.handleY == 1);
    const ExportZoneHit overlap = ExportZoneHitTest(zones, 75.0, 75.0, 8.0);
    MIDORI_CHECK(t, overlap.id == 1 && overlap.mode == ExportZoneDragMode::Move);
    const ExportZoneHit second = ExportZoneHitTest(zones, 130.0, 130.0, 8.0);
    MIDORI_CHECK(t, second.id == 2 && second.mode == ExportZoneDragMode::Move);
    const ExportZoneHit miss = ExportZoneHitTest(zones, 300.0, 300.0, 8.0);
    MIDORI_CHECK(t, miss.id == 0 && miss.mode == ExportZoneDragMode::None);

    // Resizing keeps the opposite corner anchored and clamps to [1, kPlatformImageSideMax].
    const ExportZone base{.x = 100, .y = 200, .width = 400, .height = 200, .id = 1};
    const ExportZone stretched = ExportZoneResize(base, 1, 0, 700.4, 250.0, false);
    MIDORI_CHECK(t, stretched.x == 100 && stretched.y == 200 && stretched.width == 600 && stretched.height == 200);
    const ExportZone clampedMin = ExportZoneResize(base, -1, -1, 900.0, 900.0, false);
    MIDORI_CHECK(t, clampedMin.x == 499 && clampedMin.y == 399 && clampedMin.width == 1 && clampedMin.height == 1);
    const ExportZone keepRatio = ExportZoneResize(base, 1, 1, 900.0, 450.0, true);
    MIDORI_CHECK(t, keepRatio.x == 100 && keepRatio.y == 200 && keepRatio.width == 800 && keepRatio.height == 400);

    // Creation from two drag points clamps and rejects empty boxes.
    std::int64_t x = 0;
    std::int64_t y = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    MIDORI_CHECK(t, !ExportZoneFromPoints(10.1, 20.2, 10.2, 20.3, x, y, w, h));
    MIDORI_CHECK(t, ExportZoneFromPoints(200.0, 300.0, 50.0, 100.0, x, y, w, h));
    MIDORI_CHECK(t, x == 50 && y == 100 && w == 150 && h == 200);
}

} // namespace Midori
