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
}

} // namespace Midori
