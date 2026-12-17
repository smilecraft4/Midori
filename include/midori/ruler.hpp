#pragma once

#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

namespace Midori {

// Extensible ruler types. Future kinds (Ellipse, Perspective) add a value here, a payload struct in Ruler,
// and cases in RulerSnapOne, RulerHitTest, RulersSerialize/Deserialize and the overlay renderer.
enum struct RulerKind : std::uint8_t {
    Line,
    SymmetryAxial,
    SymmetryRadial,
    Count_,
};

[[nodiscard]] constexpr bool RulerIsSymmetry(RulerKind kind) noexcept {
    return kind == RulerKind::SymmetryAxial || kind == RulerKind::SymmetryRadial;
}

constexpr std::uint32_t kRadialSymmetryMin = 2;
constexpr std::uint32_t kRadialSymmetryMax = 32;
constexpr std::uint32_t kRadialSymmetryDefault = 6;
// Screen-space distance in DIPs from a radial symmetry's center to its rotation handle.
constexpr double kRulerRadialHandleDips = 36.0;

// Infinite straight line passing through two control points in canvas units. Used by Line and SymmetryAxial.
struct LineRuler {
    double ax{};
    double ay{};
    double bx{};
    double by{};
};

// Radial symmetry around `(cx, cy)` with `count` evenly spaced axes starting at `angle` radians.
struct RadialSymmetry {
    double cx{};
    double cy{};
    double angle{};
    std::uint32_t count{kRadialSymmetryDefault};
};

// A guide or symmetry axis on a canvas. Stored in the canvas file under CanvasFileMeta::Rulers; stays out of undo
// history. For symmetry rulers, `selected` and `enabled` stay synced: selecting activates, unselecting disables.
struct Ruler {
    LineRuler line;
    RadialSymmetry radial;
    std::uint32_t id{}; // per-canvas stable id, never 0
    RulerKind kind{RulerKind::Line};
    bool enabled{true}; // Line: snaps strokes; Symmetry: active (synced with selected)
    bool selected{};    // runtime selection in the tool panel and on canvas
};

// Result of snapping a canvas point to a guide ruler.
struct RulerSnap {
    double x{};
    double y{};
    double distance{};
    std::uint32_t id{}; // 0 when no ruler snapped
    bool snapped{};
};

// 2D rigid isometry (reflection for axial symmetry, rotation for radial symmetry).
// Point: (xx*x + xy*y + tx, yx*x + yy*y + ty). Vector: (xx*vx + xy*vy, yx*vx + yy*vy).
struct RulerSymmetryTransform {
    double xx{1.0};
    double xy{};
    double yx{};
    double yy{1.0};
    double tx{};
    double ty{};
};

constexpr void RulerSymmetryPoint(const RulerSymmetryTransform& t, double x, double y, double& outX,
                                  double& outY) noexcept {
    outX = (t.xx * x) + (t.xy * y) + t.tx;
    outY = (t.yx * x) + (t.yy * y) + t.ty;
}

constexpr void RulerSymmetryVector(const RulerSymmetryTransform& t, float vx, float vy, float& outVx,
                                   float& outVy) noexcept {
    outVx = static_cast<float>((t.xx * vx) + (t.xy * vy));
    outVy = static_cast<float>((t.yx * vx) + (t.yy * vy));
}

enum struct RulerDragMode : std::uint8_t {
    None,
    Create,
    Move,
    Handle,
};

struct RulerHit {
    std::uint32_t id{}; // 0 when no ruler was hit
    RulerDragMode mode{};
    std::uint8_t handleIndex{}; // Line/Axial: 0 = A, 1 = B; Radial: 0 = center, 1 = rotation handle
};

// Screen-space reach in DIPs for snapping a brush stroke to a ruler, and for picking handles/lines in the Ruler tool.
constexpr double kRulerSnapReachDips = 48.0;
constexpr double kRulerHandleReachDips = 10.0;
constexpr double kRulerLineReachDips = 8.0;
// Shift-snapped angle step when creating or adjusting a straight line or axis (15 degrees).
constexpr double kRulerAngleSnapRadians = std::numbers::pi / 12.0;

// Binary serialization for CanvasFileMeta::Rulers. Each entry records its kind and payload size so future ruler kinds
// can be added without breaking existing canvas files.
[[nodiscard]] std::vector<std::byte> RulersSerialize(std::span<const Ruler> rulers) noexcept;
// False when `data` is malformed. Assigns sequential ids starting at 1.
[[nodiscard]] bool RulersDeserialize(std::span<const std::byte> data, std::vector<Ruler>& rulers) noexcept;

[[nodiscard]] Ruler* RulerFind(std::vector<Ruler>& rulers, std::uint32_t id) noexcept;
[[nodiscard]] const Ruler* RulerFind(std::span<const Ruler> rulers, std::uint32_t id) noexcept;

// Projects `(x, y)` onto a single guide ruler, ignoring `ruler.enabled`. `snapped` is false if degenerate or symmetry.
[[nodiscard]] RulerSnap RulerSnapOne(const Ruler& ruler, double x, double y) noexcept;

// Finds the closest enabled guide ruler within `maxDistance` canvas units (pass a negative value for unlimited reach).
[[nodiscard]] RulerSnap RulerSnapBest(std::span<const Ruler> rulers, double x, double y, double maxDistance) noexcept;

// Collects independent symmetry transforms for every active (enabled) symmetry ruler in `rulers`. Each selected
// symmetry applies independently to the original stroke without composing with other symmetries.
void RulerSymmetryCollect(std::span<const Ruler> rulers, std::vector<RulerSymmetryTransform>& out) noexcept;

// Hit-tests handles first (selected rulers before unselected, front to back), then ruler lines/rays (selected before
// unselected, front to back). `radialHandleDist` is the canvas-unit distance of a radial symmetry's rotation handle.
[[nodiscard]] RulerHit RulerHitTest(std::span<const Ruler> rulers, double x, double y, double handleReach,
                                    double lineReach, double radialHandleDist = kRulerRadialHandleDips) noexcept;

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

// Clips the half-infinite ray starting at `(ox, oy)` in direction `(dx, dy)` against `[minX, maxX] x [minY, maxY]`.
// Returns false if degenerate or the ray does not intersect the rectangle.
[[nodiscard]] bool RulerRayClipToRect(double ox, double oy, double dx, double dy, double minX, double minY, double maxX,
                                      double maxY, double& outX0, double& outY0, double& outX1,
                                      double& outY1) noexcept;

} // namespace Midori
