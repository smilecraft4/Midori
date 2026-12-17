#pragma once

#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

namespace Midori {

// Extensible ruler types. Future kinds (Ellipse, Symmetry, Perspective) add a value here, a payload struct in Ruler,
// and cases in RulerSnapOne, RulerHitTest, RulersSerialize/Deserialize and the overlay renderer.
enum struct RulerKind : std::uint8_t {
    Line,
    Count_,
};

// Infinite straight line passing through two control points in canvas units.
struct LineRuler {
    double ax{};
    double ay{};
    double bx{};
    double by{};
};

// A guide on a canvas that snaps painting strokes onto its curve. Stored in the canvas file under
// CanvasFileMeta::Rulers; stays out of undo history.
struct Ruler {
    LineRuler line;
    std::uint32_t id{}; // per-canvas stable id, never 0
    RulerKind kind{RulerKind::Line};
    bool enabled{true}; // disabled rulers stay visible (dimmed) without snapping strokes
    bool selected{};    // runtime selection in the tool panel and on canvas (not saved)
};

// Result of snapping a canvas point to a ruler.
struct RulerSnap {
    double x{};
    double y{};
    double distance{};
    std::uint32_t id{}; // 0 when no ruler snapped
    bool snapped{};
};

enum struct RulerDragMode : std::uint8_t {
    None,
    Create,
    Move,
    Handle,
};

struct RulerHit {
    std::uint32_t id{}; // 0 when no ruler was hit
    RulerDragMode mode{};
    std::uint8_t handleIndex{}; // Line: 0 = point A, 1 = point B
};

// Screen-space reach in DIPs for snapping a brush stroke to a ruler, and for picking handles/lines in the Ruler tool.
constexpr double kRulerSnapReachDips = 48.0;
constexpr double kRulerHandleReachDips = 10.0;
constexpr double kRulerLineReachDips = 8.0;
// Shift-snapped angle step when creating or adjusting a straight line ruler (15 degrees).
constexpr double kRulerAngleSnapRadians = std::numbers::pi / 12.0;

// Binary serialization for CanvasFileMeta::Rulers. Each entry records its kind and payload size so future ruler kinds
// can be added without breaking existing canvas files.
[[nodiscard]] std::vector<std::byte> RulersSerialize(std::span<const Ruler> rulers) noexcept;
// False when `data` is malformed. Assigns sequential ids starting at 1.
[[nodiscard]] bool RulersDeserialize(std::span<const std::byte> data, std::vector<Ruler>& rulers) noexcept;

[[nodiscard]] Ruler* RulerFind(std::vector<Ruler>& rulers, std::uint32_t id) noexcept;
[[nodiscard]] const Ruler* RulerFind(std::span<const Ruler> rulers, std::uint32_t id) noexcept;

// Projects `(x, y)` onto a single ruler, ignoring `ruler.enabled`. `snapped` is false if the ruler is degenerate.
[[nodiscard]] RulerSnap RulerSnapOne(const Ruler& ruler, double x, double y) noexcept;

// Finds the closest enabled ruler within `maxDistance` canvas units (pass a negative value for unlimited reach).
[[nodiscard]] RulerSnap RulerSnapBest(std::span<const Ruler> rulers, double x, double y, double maxDistance) noexcept;

// Hit-tests handles first (selected rulers before unselected, front to back), then ruler curves/lines (selected before
// unselected, front to back).
[[nodiscard]] RulerHit RulerHitTest(std::span<const Ruler> rulers, double x, double y, double handleReach,
                                    double lineReach) noexcept;

// Snaps the direction from `(anchorX, anchorY)` to `(pointX, pointY)` to the nearest multiple of `stepRadians`,
// preserving distance from the anchor.
void RulerAngleSnap(double anchorX, double anchorY, double& pointX, double& pointY,
                    double stepRadians = kRulerAngleSnapRadians) noexcept;

// Angle of a straight line ruler in degrees, in (-180, 180].
[[nodiscard]] double RulerLineAngleDegrees(const LineRuler& line) noexcept;

// Clips the infinite line through `(ax, ay)` and `(bx, by)` against the axis-aligned rectangle
// `[minX, maxX] x [minY, maxY]`. Returns false if the line is degenerate or does not intersect the rectangle.
[[nodiscard]] bool RulerLineClipToRect(double ax, double ay, double bx, double by, double minX, double minY,
                                       double maxX, double maxY, double& outX0, double& outY0, double& outX1,
                                       double& outY1) noexcept;

} // namespace Midori
