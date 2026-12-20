#include "test.hpp"

#include "midori/ruler.hpp"
#include <cmath>
#include <vector>

namespace Midori {

void TestRuler(TestContext& t) noexcept {
    // Orthogonal projection onto a horizontal line.
    const Ruler horiz{.line = LineRuler{.ax = 0.0, .ay = 10.0, .bx = 100.0, .by = 10.0},
                      .id = 1,
                      .kind = RulerKind::Line,
                      .enabled = true,
                      .selected = false};
    const RulerSnap s1 = RulerSnapOne(horiz, 42.0, 25.0);
    MIDORI_CHECK(t, s1.snapped);
    MIDORI_CHECK(t, s1.id == 1);
    MIDORI_CHECK_NEAR(t, s1.x, 42.0, 1e-9);
    MIDORI_CHECK_NEAR(t, s1.y, 10.0, 1e-9);
    MIDORI_CHECK_NEAR(t, s1.distance, 15.0, 1e-9);

    // Infinite line extends beyond segment endpoints.
    const RulerSnap sBeyond = RulerSnapOne(horiz, -50.0, 4.0);
    MIDORI_CHECK(t, sBeyond.snapped);
    MIDORI_CHECK_NEAR(t, sBeyond.x, -50.0, 1e-9);
    MIDORI_CHECK_NEAR(t, sBeyond.y, 10.0, 1e-9);
    MIDORI_CHECK_NEAR(t, sBeyond.distance, 6.0, 1e-9);

    // Diagonal 45-degree line projection.
    const Ruler diag{.line = LineRuler{.ax = 0.0, .ay = 0.0, .bx = 10.0, .by = 10.0},
                     .id = 2,
                     .kind = RulerKind::Line,
                     .enabled = true,
                     .selected = true};
    const RulerSnap sDiag = RulerSnapOne(diag, 10.0, 0.0);
    MIDORI_CHECK(t, sDiag.snapped);
    MIDORI_CHECK_NEAR(t, sDiag.x, 5.0, 1e-9);
    MIDORI_CHECK_NEAR(t, sDiag.y, 5.0, 1e-9);
    MIDORI_CHECK_NEAR(t, sDiag.distance, std::hypot(5.0, 5.0), 1e-9);

    // Degenerate zero-length line does not snap.
    const Ruler degenerate{.line = LineRuler{.ax = 3.0, .ay = 3.0, .bx = 3.0, .by = 3.0}, .id = 3};
    MIDORI_CHECK(t, !RulerSnapOne(degenerate, 3.0, 3.0).snapped);

    // RulerSnapBest picks the nearest enabled ruler within maxDistance and skips disabled ones.
    Ruler disabled = horiz;
    disabled.id = 4;
    disabled.enabled = false;
    const std::vector<Ruler> list = {disabled, horiz, diag};
    const RulerSnap bestNearDiag = RulerSnapBest(list, 10.0, 9.0, 20.0);
    MIDORI_CHECK(t, bestNearDiag.snapped);
    MIDORI_CHECK(t, bestNearDiag.id == 2); // distance ~0.707 vs 1.0 to horiz
    const RulerSnap bestOutOfRange = RulerSnapBest(list, 500.0, -500.0, 10.0);
    MIDORI_CHECK(t, !bestOutOfRange.snapped);
    const RulerSnap bestUnlimited = RulerSnapBest(list, 500.0, -500.0, -1.0);
    MIDORI_CHECK(t, bestUnlimited.snapped);

    // Hit testing: handles take priority over line body, selected over unselected.
    const RulerHit hitHandle = RulerHitTest(list, 0.5, 0.5, 2.0, 5.0);
    MIDORI_CHECK(t, hitHandle.id == 2);
    MIDORI_CHECK(t, hitHandle.mode == RulerDragMode::Handle);
    MIDORI_CHECK(t, hitHandle.handleIndex == 0);

    const RulerHit hitHandleB = RulerHitTest(list, 99.5, 10.5, 2.0, 5.0);
    MIDORI_CHECK(t, hitHandleB.id == 1);
    MIDORI_CHECK(t, hitHandleB.mode == RulerDragMode::Handle);
    MIDORI_CHECK(t, hitHandleB.handleIndex == 1);

    const RulerHit hitBody = RulerHitTest(list, 50.0, 12.0, 2.0, 5.0);
    MIDORI_CHECK(t, hitBody.id == 1);
    MIDORI_CHECK(t, hitBody.mode == RulerDragMode::Move);

    const RulerHit hitMiss = RulerHitTest(list, 50.0, 80.0, 2.0, 5.0);
    MIDORI_CHECK(t, hitMiss.id == 0);
    MIDORI_CHECK(t, hitMiss.mode == RulerDragMode::None);

    // Angle snap to 15-degree increments preserves distance.
    double px = 10.0;
    double py = 1.0; // ~5.7 degrees -> snaps to 0 degrees
    const double origDist = std::hypot(px, py);
    RulerAngleSnap(0.0, 0.0, px, py);
    MIDORI_CHECK_NEAR(t, px, origDist, 1e-9);
    MIDORI_CHECK_NEAR(t, py, 0.0, 1e-9);
    MIDORI_CHECK_NEAR(t, RulerLineAngleDegrees(diag.line), 45.0, 1e-9);

    // Infinite line clipping against screen rect.
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    MIDORI_CHECK(t, RulerLineClipToRect(5.0, 5.0, 6.0, 6.0, 0.0, 0.0, 100.0, 100.0, x0, y0, x1, y1));
    MIDORI_CHECK_NEAR(t, x0, 0.0, 1e-9);
    MIDORI_CHECK_NEAR(t, y0, 0.0, 1e-9);
    MIDORI_CHECK_NEAR(t, x1, 100.0, 1e-9);
    MIDORI_CHECK_NEAR(t, y1, 100.0, 1e-9);
    MIDORI_CHECK(t, !RulerLineClipToRect(0.0, 200.0, 10.0, 200.0, 0.0, 0.0, 100.0, 100.0, x0, y0, x1, y1));

    // Serialization round-trip and malformed data rejection.
    const std::vector<Ruler> toSave = {horiz, diag, disabled};
    const std::vector<std::byte> bytes = RulersSerialize(toSave);
    std::vector<Ruler> loaded;
    MIDORI_CHECK(t, RulersDeserialize(bytes, loaded));
    MIDORI_CHECK(t, loaded.size() == 3);
    if (loaded.size() == 3) {
        MIDORI_CHECK(t, loaded[0].id == 1 && loaded[0].enabled);
        MIDORI_CHECK(t, loaded[1].id == 2 && loaded[1].enabled && !loaded[1].selected);
        MIDORI_CHECK(t, loaded[2].id == 3 && !loaded[2].enabled);
        MIDORI_CHECK_NEAR(t, loaded[1].line.bx, 10.0, 1e-9);
        MIDORI_CHECK_NEAR(t, loaded[1].line.by, 10.0, 1e-9);
    }
    const std::span<const std::byte> truncated(bytes.data(), bytes.size() - 3);
    MIDORI_CHECK(t, !RulersDeserialize(truncated, loaded));

    // Axial symmetry reflection across vertical line x = 10.
    const Ruler axialVert{.line = LineRuler{.ax = 10.0, .ay = 0.0, .bx = 10.0, .by = 100.0},
                          .radial = {},
                          .id = 10,
                          .kind = RulerKind::SymmetryAxial,
                          .enabled = true,
                          .selected = true};
    // Radial symmetry: 4-way around (0, 0).
    const Ruler radial4{.line = {},
                        .radial = RadialSymmetry{.cx = 0.0, .cy = 0.0, .angle = 0.0, .count = 4},
                        .id = 11,
                        .kind = RulerKind::SymmetryRadial,
                        .enabled = true,
                        .selected = true};
    // Inactive symmetry is skipped.
    Ruler axialOff = axialVert;
    axialOff.id = 12;
    axialOff.enabled = false;
    axialOff.selected = false;

    // Guide snapping ignores symmetry axes.
    const std::vector<Ruler> syms = {axialVert, radial4, axialOff};
    MIDORI_CHECK(t, !RulerSnapBest(syms, 10.0, 50.0, 100.0).snapped);

    // Multiple active symmetries apply independently (1 axial + 3 radial = 4 transforms, not composed).
    std::vector<RulerSymmetryTransform> transforms;
    RulerSymmetryCollect(syms, transforms);
    MIDORI_CHECK(t, transforms.size() == 4);
    if (transforms.size() == 4) {
        double sx = 0.0;
        double sy = 0.0;
        // Axial reflection of (15, 20) across x = 10 -> (5, 20).
        RulerSymmetryPoint(transforms[0], 15.0, 20.0, sx, sy);
        MIDORI_CHECK_NEAR(t, sx, 5.0, 1e-9);
        MIDORI_CHECK_NEAR(t, sy, 20.0, 1e-9);
        // Radial 4-way rotation of (10, 0) around (0, 0) -> (0, 10), (-10, 0), (0, -10).
        RulerSymmetryPoint(transforms[1], 10.0, 0.0, sx, sy);
        MIDORI_CHECK_NEAR(t, sx, 0.0, 1e-9);
        MIDORI_CHECK_NEAR(t, sy, 10.0, 1e-9);
        RulerSymmetryPoint(transforms[2], 10.0, 0.0, sx, sy);
        MIDORI_CHECK_NEAR(t, sx, -10.0, 1e-9);
        MIDORI_CHECK_NEAR(t, sy, 0.0, 1e-9);
        RulerSymmetryPoint(transforms[3], 10.0, 0.0, sx, sy);
        MIDORI_CHECK_NEAR(t, sx, 0.0, 1e-9);
        MIDORI_CHECK_NEAR(t, sy, -10.0, 1e-9);
    }

    // Radial hit test: center moves, rotation handle rotates, ray moves.
    const RulerHit hitRadCenter = RulerHitTest(syms, 0.5, 0.5, 5.0, 5.0, 36.0);
    MIDORI_CHECK(t, hitRadCenter.id == 11 && hitRadCenter.mode == RulerDragMode::Move);
    const RulerHit hitRadRot = RulerHitTest(syms, 36.0, 0.0, 5.0, 5.0, 36.0);
    MIDORI_CHECK(t, hitRadRot.id == 11 && hitRadRot.mode == RulerDragMode::Handle && hitRadRot.handleIndex == 1);
    const RulerHit hitRadRay = RulerHitTest(syms, 0.0, -80.0, 5.0, 5.0, 36.0);
    MIDORI_CHECK(t, hitRadRay.id == 11 && hitRadRay.mode == RulerDragMode::Move);

    // Ray clipping.
    MIDORI_CHECK(t, RulerRayClipToRect(50.0, 50.0, 1.0, 0.0, 0.0, 0.0, 100.0, 100.0, x0, y0, x1, y1));
    MIDORI_CHECK_NEAR(t, x0, 50.0, 1e-9);
    MIDORI_CHECK_NEAR(t, y0, 50.0, 1e-9);
    MIDORI_CHECK_NEAR(t, x1, 100.0, 1e-9);
    MIDORI_CHECK_NEAR(t, y1, 50.0, 1e-9);

    // Serialization round-trip for Line + Axial + Radial.
    const std::vector<Ruler> mixed = {horiz, axialVert, radial4, axialOff};
    const std::vector<std::byte> mixedBytes = RulersSerialize(mixed);
    std::vector<Ruler> mixedLoaded;
    MIDORI_CHECK(t, RulersDeserialize(mixedBytes, mixedLoaded));
    MIDORI_CHECK(t, mixedLoaded.size() == 4);
    if (mixedLoaded.size() == 4) {
        MIDORI_CHECK(t, mixedLoaded[0].kind == RulerKind::Line && !mixedLoaded[0].selected);
        MIDORI_CHECK(t, mixedLoaded[1].kind == RulerKind::SymmetryAxial && mixedLoaded[1].enabled
                            && mixedLoaded[1].selected);
        MIDORI_CHECK(t, mixedLoaded[2].kind == RulerKind::SymmetryRadial && mixedLoaded[2].radial.count == 4
                            && mixedLoaded[2].selected);
        MIDORI_CHECK(t, mixedLoaded[3].kind == RulerKind::SymmetryAxial && !mixedLoaded[3].enabled
                            && !mixedLoaded[3].selected);
    }

    // Perspective rig: 2-Point symmetric orthogonal VPs at yaw=45°, FOV=90° (f = refSize/2 = 500).
    // Axis mapping: 0 = X (Right, Red), 1 = Y (Up, Green), 2 = Z (Forward, Blue).
    PerspectiveRuler rig2p{
        .centerX = 100.0,
        .centerY = 200.0,
        .refSize = 1000.0,
        .fovDegrees = 90.0,
        .horizonOffset = 0.0,
        .pitchDegrees = 0.0,
        .rollDegrees = 0.0,
        .yawDegrees = 45.0,
        .mode = PerspectiveMode::TwoPoint,
        .selectedAxis = 0,
        .axes = {},
    };
    PerspectiveRigRebuild(rig2p);
    MIDORI_CHECK(t, rig2p.axes[0].finite && !rig2p.axes[1].finite && rig2p.axes[2].finite);
    MIDORI_CHECK_NEAR(t, rig2p.axes[0].vpX, -400.0, 1e-6);
    MIDORI_CHECK_NEAR(t, rig2p.axes[0].vpY, 200.0, 1e-6);
    MIDORI_CHECK_NEAR(t, rig2p.axes[2].vpX, 600.0, 1e-6);
    MIDORI_CHECK_NEAR(t, rig2p.axes[2].vpY, 200.0, 1e-6);
    // Default axis colors: X = red, Y = green, Z = blue.
    MIDORI_CHECK(t, rig2p.axes[0].color.r == kRulerColorAxisXDefault.r);
    MIDORI_CHECK(t, rig2p.axes[1].color.g == kRulerColorAxisYDefault.g);
    MIDORI_CHECK(t, rig2p.axes[2].color.b == kRulerColorAxisZDefault.b);

    // Rotating horizontal VPs via yaw preserves the orthogonal focal-length product uX * uZ = -f^2.
    PerspectiveRigRotateYaw(rig2p, -15.0); // yaw = 30°
    const double uX = rig2p.axes[0].vpX - rig2p.centerX;
    const double uZ = rig2p.axes[2].vpX - rig2p.centerX;
    MIDORI_CHECK_NEAR(t, uX * uZ, -500.0 * 500.0, 1e-4);
    MIDORI_CHECK_NEAR(t, rig2p.axes[0].vpY, 200.0, 1e-6);
    MIDORI_CHECK_NEAR(t, rig2p.axes[2].vpY, 200.0, 1e-6);

    // Back-computing camera parameters from VPs recovers FOV, roll, horizon, and yaw.
    PerspectiveRuler synced2p = rig2p;
    synced2p.fovDegrees = 60.0;
    synced2p.yawDegrees = 0.0;
    synced2p.rollDegrees = 10.0;
    PerspectiveSyncParamsFromAxes(synced2p);
    MIDORI_CHECK_NEAR(t, synced2p.fovDegrees, 90.0, 1e-4);
    MIDORI_CHECK_NEAR(t, synced2p.yawDegrees, 30.0, 1e-4);
    MIDORI_CHECK_NEAR(t, synced2p.rollDegrees, 0.0, 1e-4);

    // 3-Point perspective: positive pitch (looking down) puts horizon above center and Y (vertical) VP below center.
    PerspectiveRuler rig3p = rig2p;
    rig3p.mode = PerspectiveMode::ThreePoint;
    rig3p.pitchDegrees = 30.0;
    PerspectiveRigRebuild(rig3p);
    MIDORI_CHECK(t, rig3p.axes[0].finite && rig3p.axes[1].finite && rig3p.axes[2].finite);
    MIDORI_CHECK(t, rig3p.axes[0].vpY < rig3p.centerY);
    MIDORI_CHECK_NEAR(t, rig3p.axes[0].vpY, rig3p.axes[2].vpY, 1e-6);
    MIDORI_CHECK(t, rig3p.axes[1].vpY > rig3p.centerY);

    PerspectiveRuler synced3p = rig3p;
    synced3p.fovDegrees = 60.0;
    synced3p.pitchDegrees = 0.0;
    synced3p.yawDegrees = 0.0;
    PerspectiveSyncParamsFromAxes(synced3p);
    MIDORI_CHECK_NEAR(t, synced3p.fovDegrees, 90.0, 1e-4);
    MIDORI_CHECK_NEAR(t, synced3p.pitchDegrees, 30.0, 1e-4);
    MIDORI_CHECK_NEAR(t, synced3p.yawDegrees, 30.0, 1e-4);

    // Converging guide legs compute their intersection as the vanishing point.
    PerspectiveAxis customAxis{};
    customAxis.guideA = LineRuler{.ax = 0.0, .ay = 0.0, .bx = 10.0, .by = 10.0};
    customAxis.guideB = LineRuler{.ax = 0.0, .ay = 100.0, .bx = 10.0, .by = 90.0};
    PerspectiveAxisUpdateFromGuides(customAxis);
    MIDORI_CHECK(t, customAxis.finite);
    MIDORI_CHECK_NEAR(t, customAxis.vpX, 50.0, 1e-6);
    MIDORI_CHECK_NEAR(t, customAxis.vpY, 50.0, 1e-6);

    // Parallel guide legs switch the axis to infinite.
    customAxis.guideB = LineRuler{.ax = 0.0, .ay = 10.0, .bx = 10.0, .by = 20.0};
    PerspectiveAxisUpdateFromGuides(customAxis);
    MIDORI_CHECK(t, !customAxis.finite);

    // Axis auto-detection, snapping, curve evaluation, and cycling.
    Ruler perspRuler{
        .line = {},
        .radial = {},
        .perspective = rig2p,
        .color = RulerColor{200, 100, 250, 255},
        .id = 20,
        .kind = RulerKind::Perspective,
        .enabled = true,
        .selected = true,
    };
    perspRuler.perspective.axes[0].color = RulerColor{255, 80, 40, 255};
    // Moving vertically from knot (100, 100) picks vertical Y axis (index 1).
    const std::uint8_t pickedVert = PerspectivePickAxis(perspRuler.perspective, 100.0, 100.0, 100.0, 150.0);
    MIDORI_CHECK(t, pickedVert == 1);
    const RulerSnap snapVert = PerspectiveSnapAxis(perspRuler, 1, 100.0, 100.0, 125.0, 160.0);
    MIDORI_CHECK(t, snapVert.snapped && snapVert.id == 20);
    MIDORI_CHECK_NEAR(t, snapVert.x, 100.0, 1e-6);
    MIDORI_CHECK_NEAR(t, snapVert.y, 160.0, 1e-6);

    std::vector<PerspectiveGuideSegment> curveSegs;
    PerspectiveEvaluateCurve(perspRuler.perspective, 1, 100.0, 100.0, 0.0, 0.0, 400.0, 400.0, curveSegs);
    MIDORI_CHECK(t, curveSegs.size() == 1 && curveSegs[0].points.size() == 2);

    // Axis cycling skips disabled axes: Auto(0) -> X(1) -> Z(3) -> Auto(0).
    perspRuler.perspective.axes[1].enabled = false;
    PerspectiveCycleAxis(perspRuler.perspective, 1);
    MIDORI_CHECK(t, perspRuler.perspective.selectedAxis == 1);
    PerspectiveCycleAxis(perspRuler.perspective, 1);
    MIDORI_CHECK(t, perspRuler.perspective.selectedAxis == 3);
    PerspectiveCycleAxis(perspRuler.perspective, 1);
    MIDORI_CHECK(t, perspRuler.perspective.selectedAxis == 0);
    PerspectiveCycleAxis(perspRuler.perspective, -1);
    MIDORI_CHECK(t, perspRuler.perspective.selectedAxis == 3);
    perspRuler.perspective.axes[1].enabled = true;

    // Hit testing a perspective rig's VP dot, guide leg edge, and center handle.
    const std::vector<Ruler> perspList = {perspRuler};
    const RulerHit hitVp0 =
        RulerHitTest(perspList, perspRuler.perspective.axes[0].vpX, perspRuler.perspective.axes[0].vpY, 8.0, 6.0);
    MIDORI_CHECK(t, hitVp0.id == 20 && hitVp0.mode == RulerDragMode::Handle && hitVp0.handleIndex == 0);
    const LineRuler& leg0A = perspRuler.perspective.axes[0].guideA;
    const RulerHit hitLeg0A =
        RulerHitTest(perspList, (leg0A.ax + leg0A.bx) * 0.5, (leg0A.ay + leg0A.by) * 0.5, 4.0, 6.0);
    MIDORI_CHECK(t, hitLeg0A.id == 20 && hitLeg0A.mode == RulerDragMode::Handle
                        && hitLeg0A.handleIndex == kPerspectiveHandleLegBase);
    const RulerHit hitCenter = RulerHitTest(perspList, 100.0, 200.0, 8.0, 6.0);
    MIDORI_CHECK(t, hitCenter.id == 20 && hitCenter.mode == RulerDragMode::Move);

    // Serialization round-trip for custom colors on Line + Perspective rulers.
    Ruler coloredLine = horiz;
    coloredLine.color = RulerColor{10, 200, 150, 255};
    const std::vector<Ruler> withPersp = {coloredLine, perspRuler};
    const std::vector<std::byte> perspBytes = RulersSerialize(withPersp);
    std::vector<Ruler> perspLoaded;
    MIDORI_CHECK(t, RulersDeserialize(perspBytes, perspLoaded));
    MIDORI_CHECK(t, perspLoaded.size() == 2);
    if (perspLoaded.size() == 2) {
        MIDORI_CHECK(t, perspLoaded[0].color.r == 10 && perspLoaded[0].color.g == 200 && perspLoaded[0].color.b == 150);
        MIDORI_CHECK(t, perspLoaded[1].kind == RulerKind::Perspective);
        MIDORI_CHECK(t, perspLoaded[1].perspective.mode == PerspectiveMode::TwoPoint);
        MIDORI_CHECK_NEAR(t, perspLoaded[1].perspective.fovDegrees, 90.0, 1e-9);
        MIDORI_CHECK_NEAR(t, perspLoaded[1].perspective.axes[0].vpX, perspRuler.perspective.axes[0].vpX, 1e-9);
        MIDORI_CHECK(t, perspLoaded[1].perspective.axes[0].color.r == 255
                            && perspLoaded[1].perspective.axes[0].color.g == 80
                            && perspLoaded[1].perspective.axes[0].color.b == 40);
    }

    // Perspective plane projection / unprojection round-trip for XY, XZ, YZ planes.
    for (const PerspectivePlane plane : {PerspectivePlane::XY, PerspectivePlane::XZ, PerspectivePlane::YZ}) {
        const PerspectivePlaneFrame frame = PerspectivePlaneBuild(rig3p, plane, 180.0, 260.0);
        MIDORI_CHECK(t, frame.valid);
        double sx = 0.0;
        double sy = 0.0;
        MIDORI_CHECK(t, PerspectivePlaneProject(frame, 40.0, -25.0, sx, sy));
        double rp = 0.0;
        double rq = 0.0;
        MIDORI_CHECK(t, PerspectivePlaneUnproject(frame, sx, sy, rp, rq));
        MIDORI_CHECK_NEAR(t, rp, 40.0, 1e-5);
        MIDORI_CHECK_NEAR(t, rq, -25.0, 1e-5);
    }

    // Off-axis XZ floor rotation (far below horizon) preserves area instead of pinhole-stretching.
    const PerspectivePlaneFrame offAxisXz = PerspectivePlaneBuild(rig2p, PerspectivePlane::XZ, 100.0, 1200.0);
    MIDORI_CHECK(t, offAxisXz.valid);
    const auto quadArea = [&](double angleRad) noexcept -> double {
        const double c = std::cos(angleRad);
        const double s = std::sin(angleRad);
        constexpr std::array<std::array<double, 2>, 4> kBox = {{{-100.0, -40.0}, {100.0, -40.0}, {100.0, 40.0}, {-100.0, 40.0}}};
        std::array<PerspectivePoint, 4> pts{};
        for (std::size_t i = 0; i < 4; ++i) {
            const double p = (c * kBox[i][0]) - (s * kBox[i][1]);
            const double q = (s * kBox[i][0]) + (c * kBox[i][1]);
            if (!PerspectivePlaneProject(offAxisXz, p, q, pts[i].x, pts[i].y)) {
                return 0.0;
            }
        }
        double area2 = 0.0;
        for (std::size_t i = 0; i < 4; ++i) {
            const std::size_t j = (i + 1) % 4;
            area2 += (pts[i].x * pts[j].y) - (pts[j].x * pts[i].y);
        }
        return std::abs(area2) * 0.5;
    };
    const double area0 = quadArea(0.0);
    const double area45 = quadArea(std::numbers::pi * 0.25);
    const double area90 = quadArea(std::numbers::pi * 0.5);
    MIDORI_CHECK(t, area0 > 0.0);
    MIDORI_CHECK(t, std::abs(area45 - area0) / area0 < 0.15);
    MIDORI_CHECK(t, std::abs(area90 - area0) / area0 < 0.15);

    // Gradual fisheye (k = 0.5) and full 5-point stereographic fisheye (k = 1.0).
    Ruler fisheyeRuler = perspRuler;
    fisheyeRuler.perspective.mode = PerspectiveMode::OnePoint;
    fisheyeRuler.perspective.yawDegrees = 0.0;
    fisheyeRuler.perspective.fisheye = 1.0;
    PerspectiveRigRebuild(fisheyeRuler.perspective);

    // Full stereographic 1P produces 2 opposite VPs on the fisheye rim for X and Y, and 1 center VP for Z.
    std::vector<PerspectivePoint> vpsX;
    std::vector<PerspectivePoint> vpsY;
    std::vector<PerspectivePoint> vpsZ;
    PerspectiveCollectVps(fisheyeRuler.perspective, 0, vpsX);
    PerspectiveCollectVps(fisheyeRuler.perspective, 1, vpsY);
    PerspectiveCollectVps(fisheyeRuler.perspective, 2, vpsZ);
    MIDORI_CHECK(t, vpsX.size() == 2);
    MIDORI_CHECK(t, vpsY.size() == 2);
    MIDORI_CHECK(t, vpsZ.size() == 1);

    // Curved guide evaluation emits a multi-point arc, and snapping onto the arc is idempotent.
    std::vector<PerspectiveGuideSegment> fishSegs;
    PerspectiveEvaluateCurve(fisheyeRuler.perspective, 0, 200.0, 350.0, -1000.0, -1000.0, 1200.0, 1200.0, fishSegs);
    MIDORI_CHECK(t, !fishSegs.empty() && fishSegs[0].points.size() > 8);
    const RulerSnap fishSnap1 = PerspectiveSnapAxis(fisheyeRuler, 0, 200.0, 350.0, 320.0, 390.0);
    MIDORI_CHECK(t, fishSnap1.snapped);
    const RulerSnap fishSnap2 = PerspectiveSnapAxis(fisheyeRuler, 0, 200.0, 350.0, fishSnap1.x, fishSnap1.y);
    MIDORI_CHECK(t, fishSnap2.snapped);
    MIDORI_CHECK_NEAR(t, fishSnap2.x, fishSnap1.x, 1e-4);
    MIDORI_CHECK_NEAR(t, fishSnap2.y, fishSnap1.y, 1e-4);

    // Serialization round-trip preserves fisheye curvature and grid density.
    fisheyeRuler.perspective.gridDensity = 2.5;
    const std::vector<std::byte> fishBytes = RulersSerialize(std::span<const Ruler>(&fisheyeRuler, 1));
    std::vector<Ruler> fishLoaded;
    MIDORI_CHECK(t, RulersDeserialize(fishBytes, fishLoaded));
    MIDORI_CHECK(t, fishLoaded.size() == 1);
    if (fishLoaded.size() == 1) {
        MIDORI_CHECK_NEAR(t, fishLoaded[0].perspective.fisheye, 1.0, 1e-9);
        MIDORI_CHECK_NEAR(t, fishLoaded[0].perspective.gridDensity, 2.5, 0.03);
    }

    // Small cursor crosshair box in fisheye mode must always emit valid segments for X, Y, and Z.
    for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
        std::vector<PerspectiveGuideSegment> smallSegs;
        PerspectiveEvaluateCurve(fisheyeRuler.perspective, a, 240.0, 310.0, 200.0, 270.0, 280.0, 350.0, smallSegs);
        MIDORI_CHECK(t, !smallSegs.empty() && smallSegs[0].points.size() >= 4);
    }

    // 3D axial preview grid emits foreshortened segments for X/Y/Z and respects density = 0 (Off).
    std::vector<PerspectiveGridSegment> gridSegs;
    PerspectiveBuildAxialGrid(fisheyeRuler.perspective, -400.0, -400.0, 600.0, 600.0, 1.0, gridSegs);
    MIDORI_CHECK(t, !gridSegs.empty());
    bool sawX = false;
    bool sawY = false;
    bool sawZ = false;
    for (const PerspectiveGridSegment& seg : gridSegs) {
        MIDORI_CHECK(t, seg.opacity > 0.0f && seg.opacity <= 1.0f);
        sawX = sawX || seg.axis == 0;
        sawY = sawY || seg.axis == 1;
        sawZ = sawZ || seg.axis == 2;
    }
    MIDORI_CHECK(t, sawX && sawY && sawZ);
    fisheyeRuler.perspective.gridDensity = 0.0;
    PerspectiveBuildAxialGrid(fisheyeRuler.perspective, -400.0, -400.0, 600.0, 600.0, 1.0, gridSegs);
    MIDORI_CHECK(t, gridSegs.empty());

    // Fisheye perspective plane projection / unprojection round-trip for XY, XZ, YZ planes.
    for (const PerspectivePlane plane : {PerspectivePlane::XY, PerspectivePlane::XZ, PerspectivePlane::YZ}) {
        const PerspectivePlaneFrame fFrame = PerspectivePlaneBuild(fisheyeRuler.perspective, plane, 240.0, 320.0);
        MIDORI_CHECK(t, fFrame.valid);
        MIDORI_CHECK_NEAR(t, fFrame.fisheye, 1.0, 1e-9);
        double sx = 0.0;
        double sy = 0.0;
        MIDORI_CHECK(t, PerspectivePlaneProject(fFrame, 55.0, -35.0, sx, sy));
        double rp = 0.0;
        double rq = 0.0;
        MIDORI_CHECK(t, PerspectivePlaneUnproject(fFrame, sx, sy, rp, rq));
        MIDORI_CHECK_NEAR(t, rp, 55.0, 1e-4);
        MIDORI_CHECK_NEAR(t, rq, -35.0, 1e-4);
    }
}

} // namespace Midori
