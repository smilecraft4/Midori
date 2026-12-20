#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

namespace Midori {

// Extensible ruler types. Future kinds (Ellipse, curved Perspective modes) add a value here, a payload struct in Ruler,
// and cases in RulerSnapOne, RulerHitTest, RulersSerialize/Deserialize and the overlay renderer.
enum struct RulerKind : std::uint8_t {
    Line,
    SymmetryAxial,
    SymmetryRadial,
    Perspective,
    Count_,
};

// Perspective projection modes. Higher-degree curved modes (FivePoint, Equirectangular) extend this enum and reuse the
// same PerspectiveRuler camera basis and curve-based evaluation API.
enum struct PerspectiveMode : std::uint8_t {
    OnePoint,
    TwoPoint,
    ThreePoint,
    Count_,
};

// Perspective plane used to align a 2D transform box with two vanishing-point axes of a PerspectiveRuler.
enum struct PerspectivePlane : std::uint8_t {
    None, // Standard 2D transform
    XY,   // X (Right) + Y (Up)
    XZ,   // X (Right) + Z (Forward)
    YZ,   // Z (Forward) + Y (Up)
    Count_,
};

struct PerspectivePlaneFrame {
    double centerX{};
    double centerY{};
    double principalU{};
    double principalV{};
    double focalLength{500.0};
    double cosRoll{1.0};
    double sinRoll{};
    double origX{};
    double origY{};
    double origZ{500.0};
    double ux{1.0};
    double uy{};
    double uz{};
    double vx{};
    double vy{1.0};
    double vz{};
    double nx{};
    double ny{};
    double nz{1.0};
    double fisheye{};
    PerspectivePlane plane{PerspectivePlane::None};
    bool valid{};
};

constexpr std::uint8_t kPerspectiveAxesMax = 3;
constexpr std::uint8_t kPerspectiveAxisNone = 0xFF;
constexpr double kPerspectiveFovMin = 20.0;
constexpr double kPerspectiveFovMax = 120.0;
constexpr double kPerspectiveFovDefault = 60.0;
constexpr double kPerspectivePitchMin = -60.0;
constexpr double kPerspectivePitchMax = 60.0;
constexpr double kPerspectiveRollMin = -45.0;
constexpr double kPerspectiveRollMax = 45.0;
constexpr double kPerspectiveYawMin = -85.0;
constexpr double kPerspectiveYawMax = 85.0;
constexpr double kPerspectiveYawDefault = 35.0;
constexpr double kPerspectiveHorizonMin = -0.5;
constexpr double kPerspectiveHorizonMax = 0.5;
constexpr double kPerspectiveFisheyeMin = 0.0;
constexpr double kPerspectiveFisheyeMax = 1.0;
constexpr double kPerspectiveGridDensityMin = 0.0;
constexpr double kPerspectiveGridDensityMax = 4.0;
constexpr double kPerspectiveGridDensityDefault = 1.0;
constexpr double kPerspectiveDeadzoneDips = 6.0;

// Handle indices for RulerKind::Perspective in RulerHit::handleIndex.
constexpr std::uint8_t kPerspectiveHandleVpBase = 0;    // 0..2: vanishing point dot for axis 0(X)..2(Z)
constexpr std::uint8_t kPerspectiveHandleGuideBase = 3; // 3..14: 3 + axis*4 + {0=A.a, 1=A.b, 2=B.a, 3=B.b}
constexpr std::uint8_t kPerspectiveHandleCenter = 15;   // rig center / horizon move handle
constexpr std::uint8_t kPerspectiveHandleLegBase = 16;  // 16..21: 16 + axis*2 + {0=guideA edge, 1=guideB edge}

struct RulerColor {
    std::uint8_t r{};
    std::uint8_t g{};
    std::uint8_t b{};
    std::uint8_t a{255};
};

constexpr RulerColor kRulerColorLineDefault{168, 85, 247, 255};     // purple
constexpr RulerColor kRulerColorSymmetryDefault{250, 204, 21, 255}; // yellow
constexpr RulerColor kRulerColorAxisXDefault{239, 68, 68, 255};     // red   (X = right)
constexpr RulerColor kRulerColorAxisYDefault{34, 197, 94, 255};     // green (Y = up)
constexpr RulerColor kRulerColorAxisZDefault{59, 130, 246, 255};    // blue  (Z = forward)

[[nodiscard]] constexpr bool RulerIsSymmetry(RulerKind kind) noexcept {
    return kind == RulerKind::SymmetryAxial || kind == RulerKind::SymmetryRadial;
}

[[nodiscard]] constexpr RulerColor RulerDefaultColor(RulerKind kind) noexcept {
    return RulerIsSymmetry(kind) ? kRulerColorSymmetryDefault : kRulerColorLineDefault;
}

[[nodiscard]] constexpr RulerColor PerspectiveAxisDefaultColor(std::uint8_t axisIndex) noexcept {
    return axisIndex == 0 ? kRulerColorAxisXDefault
         : axisIndex == 1 ? kRulerColorAxisYDefault
                          : kRulerColorAxisZDefault;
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

// One vanishing-point axis of a perspective rig (0 = X/Right, 1 = Y/Up, 2 = Z/Forward). When `finite` is true, guide
// lines converge at `(vpX, vpY)`. When `finite` is false (point at infinity), guide lines are parallel with unit
// direction `(dirX, dirY)`. `guideA` and `guideB` are two on-canvas converging guide legs whose intersection defines
// `(vpX, vpY)`.
struct PerspectiveAxis {
    double vpX{};
    double vpY{};
    double dirX{1.0};
    double dirY{};
    LineRuler guideA;
    LineRuler guideB;
    RulerColor color{0, 0, 0, 0}; // a == 0 uses PerspectiveAxisDefaultColor(axisIndex)
    bool finite{true};
    bool enabled{true};
};

// Camera-parametrized perspective rig (1-Point, 2-Point, 3-Point) with editable vanishing points and converging guide
// legs. The camera basis (`center`, `refSize`, `fovDegrees`, `pitchDegrees`, `rollDegrees`, `yawDegrees`) is shared
// with future curved projections (5-Point fisheye, 360° equirectangular).
struct PerspectiveRuler {
    double centerX{};
    double centerY{};
    double refSize{1000.0};
    double fovDegrees{kPerspectiveFovDefault};
    double horizonOffset{}; // 1P/2P vertical horizon offset in `refSize` units (-0.5..0.5)
    double pitchDegrees{};  // 3P vertical camera pitch (-60..60 deg)
    double rollDegrees{};   // horizon tilt / Dutch angle (-45..45 deg)
    double yawDegrees{kPerspectiveYawDefault}; // 2P/3P horizontal grid rotation; 1P horizontal VP offset
    double fisheye{};       // 0.0 = rectilinear pinhole, 1.0 = full stereographic 5-point fisheye
    double gridDensity{kPerspectiveGridDensityDefault}; // 0.0 = off, 1.0 = standard, up to 4.0 = dense axial grid
    PerspectiveMode mode{PerspectiveMode::TwoPoint};
    std::uint8_t selectedAxis{}; // 0 = Auto (deadzone detect), 1..3 = locked to axis (selectedAxis - 1)
    std::array<PerspectiveAxis, kPerspectiveAxesMax> axes{};
};

struct PerspectivePoint {
    double x{};
    double y{};
};

// One continuous polyline segment of an evaluated perspective guide curve (linear modes emit 2-point segments; future
// curved modes emit sampled polylines and may emit multiple segments when wrapping across a 360° seam).
struct PerspectiveGuideSegment {
    std::vector<PerspectivePoint> points;
};

struct PerspectiveGridSegment {
    double x0{};
    double y0{};
    double x1{};
    double y1{};
    float opacity{}; // 0..1 foreshortening & hierarchy opacity weight
    std::uint8_t axis{}; // 0 = X, 1 = Y, 2 = Z
};

struct PerspectiveAxisTangentResult {
    double dx{};
    double dy{};
    bool valid{};
};

// A guide or symmetry axis on a canvas. Stored in the canvas file under CanvasFileMeta::Rulers; stays out of undo
// history. For symmetry rulers, `selected` and `enabled` stay synced: selecting activates, unselecting disables.
struct Ruler {
    LineRuler line;
    RadialSymmetry radial;
    PerspectiveRuler perspective;
    RulerColor color{kRulerColorLineDefault};
    std::uint32_t id{}; // per-canvas stable id, never 0
    RulerKind kind{RulerKind::Line};
    bool enabled{true}; // Line/Perspective: snaps strokes; Symmetry: active (synced with selected)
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

// Rebuilds all vanishing points and on-canvas converging guide legs from `rig`'s camera parameters (`mode`, `fovDegrees`,
// `horizonOffset`, `pitchDegrees`, `rollDegrees`, `yawDegrees`, `centerX/Y`, `refSize`).
void PerspectiveRigRebuild(PerspectiveRuler& rig) noexcept;

// Computes an axis's vanishing point as the intersection of its two converging guide legs `guideA` and `guideB`.
// If the legs are nearly parallel, marks the axis as infinite (`finite = false`) with their shared direction.
void PerspectiveAxisUpdateFromGuides(PerspectiveAxis& axis) noexcept;

// Repositions an axis's two converging guide legs around `(centerX, centerY)` so they point cleanly at its current VP
// (or parallel direction when infinite).
void PerspectiveAxisSyncGuides(PerspectiveAxis& axis, double centerX, double centerY, double refSize) noexcept;

// Moves a finite vanishing point and keeps its two converging guide legs aligned with the new VP.
void PerspectiveAxisSetVp(PerspectiveAxis& axis, double vpX, double vpY) noexcept;

// Translates an entire perspective rig (center, VPs, and guide legs) by `(dx, dy)`.
void PerspectiveRigTranslate(PerspectiveRuler& rig, double dx, double dy) noexcept;

// Rotates the rig's horizontal vanishing points along the horizon by `deltaYawDegrees` (updates `yawDegrees` and
// rebuilds the rig cleanly).
void PerspectiveRigRotateYaw(PerspectiveRuler& rig, double deltaYawDegrees) noexcept;

// Back-computes `fovDegrees`, `horizonOffset`, `pitchDegrees`, `rollDegrees`, and `yawDegrees` from the current
// vanishing point positions so UI sliders stay in sync when VPs or guide legs are dragged on the canvas.
void PerspectiveSyncParamsFromAxes(PerspectiveRuler& rig) noexcept;

// Returns the horizon line as a `LineRuler` in canvas coordinates.
[[nodiscard]] LineRuler PerspectiveHorizonLine(const PerspectiveRuler& rig) noexcept;

// Unit tangent of `axisIndex` passing through `(knotX, knotY)`.
[[nodiscard]] PerspectiveAxisTangentResult PerspectiveAxisTangent(const PerspectiveRuler& rig, std::uint8_t axisIndex,
                                                                  double knotX, double knotY) noexcept;

// Picks the enabled axis (`0..2`) whose guide curve tangent at `(knotX, knotY)` best aligns with `(curX - knotX,
// curY - knotY)`. Returns `kPerspectiveAxisNone` if no axis is valid.
[[nodiscard]] std::uint8_t PerspectivePickAxis(const PerspectiveRuler& rig, double knotX, double knotY, double curX,
                                               double curY) noexcept;

// Projects `(x, y)` onto the guide curve of `axisIndex` passing through the pinned knot `(knotX, knotY)`.
[[nodiscard]] RulerSnap PerspectiveSnapAxis(const Ruler& ruler, std::uint8_t axisIndex, double knotX, double knotY,
                                            double x, double y) noexcept;

// Evaluates the drawable guide curve(s) for `axisIndex` passing through `(knotX, knotY)`, clipped to
// `[minX, maxX] x [minY, maxY]` in canvas coordinates.
void PerspectiveEvaluateCurve(const PerspectiveRuler& rig, std::uint8_t axisIndex, double knotX, double knotY,
                              double minX, double minY, double maxX, double maxY,
                              std::vector<PerspectiveGuideSegment>& out) noexcept;
// Builds a 3D axial preview grid (X, Y, Z) in the rig's coordinate frame with per-segment foreshortening opacity fade
// based on screen-space neighbor spacing (`canvasToDips` converts canvas units to screen DIPs).
void PerspectiveBuildAxialGrid(const PerspectiveRuler& rig, double minX, double minY, double maxX, double maxY,
                               double canvasToDips, std::vector<PerspectiveGridSegment>& out) noexcept;

// Collects all visible canvas-space vanishing point positions for `axisIndex` (1 for linear finite VPs, up to 2
// opposite VPs in gradual/full fisheye mode).
void PerspectiveCollectVps(const PerspectiveRuler& rig, std::uint8_t axisIndex,
                           std::vector<PerspectivePoint>& out) noexcept;

// Cycles `rig.selectedAxis` forward (`delta > 0`) or backward (`delta < 0`) through Auto (0) and each enabled axis.
void PerspectiveCycleAxis(PerspectiveRuler& rig, int delta) noexcept;

// Builds a 3D plane frame anchored at canvas point `(anchorX, anchorY)` aligned with `plane` (XY, XZ, or YZ) of `rig`.
[[nodiscard]] PerspectivePlaneFrame PerspectivePlaneBuild(const PerspectiveRuler& rig, PerspectivePlane plane,
                                                          double anchorX, double anchorY) noexcept;
// Projects plane coordinates `(p, q)` through `frame`'s camera to canvas coordinates `(outX, outY)`.
// Returns false if the 3D point lies behind the camera near plane.
[[nodiscard]] bool PerspectivePlaneProject(const PerspectivePlaneFrame& frame, double p, double q, double& outX,
                                           double& outY) noexcept;
// Intersects the camera ray through canvas `(canvasX, canvasY)` with `frame`'s plane, returning plane coords `(outP,
// outQ)`. Returns false if the ray does not hit in front of the near plane.
[[nodiscard]] bool PerspectivePlaneUnproject(const PerspectivePlaneFrame& frame, double canvasX, double canvasY,
                                             double& outP, double& outQ) noexcept;

} // namespace Midori
