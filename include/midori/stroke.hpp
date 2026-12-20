#pragma once

#include "midori/canvas.hpp"
#include "midori/color.hpp"
#include "midori/mdsl.hpp"
#include "midori/tile.hpp"
#include "midori/tool.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Midori {

constexpr std::uint32_t kStrokeDabMax = 1 << 16;

// Mirrors kStroke* in stroke.cs.hlsl.
enum struct StrokeMode : std::uint8_t {
    Paint,
    Erase,
    Replace,   // the color times the coverage, whatever was below: a selection that replaces the last one
    Intersect, // what was below times the coverage
    Exclude,   // what was below where nothing covers, its opposite where the color does
};

enum struct StrokeShape : std::uint8_t {
    Brush,     // dabs along the path
    Rect,      // one dab, the rectangle from the first point to the last
    Lasso,     // the polygon through the dabs, one per point, closed back to the first
    Transform, // no dab: the selected pixels of the layer and the selection with them, placed by StrokeState::transform
    FillRect,    // the brush over a polygon: dabs[0] is its stamp, the rectangle from the first point to the last its
                 // four corners after it
    FillLasso,   // the same over the polygon through the points, closed back to the first
    ColorAdjust, // no dab: hue/saturation/contrast and levels applied to the active layer inside the selection
    Liquify,     // interactive GPU inverse-warp dabs (Push, Bloat, Pinch, Twirl) across target layers
};

enum struct ColorAdjustMode : std::uint8_t {
    ColorTweak, // Hue / Saturation / Contrast (Ctrl+U)
    Levels,     // Bezier curve + channel mask (Ctrl+L)
};

constexpr std::uint8_t kColorChannelR = 1u << 0;
constexpr std::uint8_t kColorChannelG = 1u << 1;
constexpr std::uint8_t kColorChannelB = 1u << 2;
constexpr std::uint8_t kColorChannelA = 1u << 3;
constexpr std::uint8_t kColorChannelsRgb = kColorChannelR | kColorChannelG | kColorChannelB;

// Hue/Saturation/Contrast (ColorTweak) or Bezier curve + channel mask (Levels) applied inside the active selection.
struct ColorAdjustParams {
    Curve curve;                             // Levels: monotone cubic Bezier curve
    float hue{};                             // ColorTweak: degrees, [-180, 180]
    float saturation{};                      // ColorTweak: [-1, 1], -1 = grayscale, 0 = unchanged
    float lightness{};                       // ColorTweak: [-1, 1], -1 = black, 0 = unchanged, +1 = white
    float contrast{};                        // ColorTweak: [-1, 1], 0 = unchanged
    ColorAdjustMode mode{ColorAdjustMode::ColorTweak};
    std::uint8_t channels{kColorChannelsRgb}; // Levels: R, G, B on by default, A off

    bool operator==(const ColorAdjustParams&) const = default;
};

// CPU reference implementation mirroring color_adjust.cs.hlsl (straight sRGB input/output).
[[nodiscard]] inline Color::Srgb ColorAdjustApply(Color::Srgb color, const ColorAdjustParams& params) noexcept {
    if (params.mode == ColorAdjustMode::Levels) {
        std::array<float, kCurveSamples> lut{};
        CurveBake(params.curve, lut);
        const float a = (params.channels & kColorChannelA) != 0 ? CurveSample(lut, color.a) : color.a;
        const bool hasColor = color.a > 1e-5f;
        const float r = (hasColor && (params.channels & kColorChannelR) != 0) ? CurveSample(lut, color.r) : color.r;
        const float g = (hasColor && (params.channels & kColorChannelG) != 0) ? CurveSample(lut, color.g) : color.g;
        const float b = (hasColor && (params.channels & kColorChannelB) != 0) ? CurveSample(lut, color.b) : color.b;
        return Color::Srgb{.r = r, .g = g, .b = b, .a = a};
    }

    float r = color.r;
    float g = color.g;
    float b = color.b;

    const float maxC = std::max({r, g, b});
    const float minC = std::min({r, g, b});
    const float delta = maxC - minC;
    float h = 0.0f;
    if (delta > 1e-6f) {
        if (maxC == r) {
            h = std::fmod((g - b) / delta, 6.0f);
        } else if (maxC == g) {
            h = ((b - r) / delta) + 2.0f;
        } else {
            h = ((r - g) / delta) + 4.0f;
        }
        h /= 6.0f;
        if (h < 0.0f) {
            h += 1.0f;
        }
    }
    float s = maxC > 1e-6f ? delta / maxC : 0.0f;
    const float v = maxC;

    h = h + (params.hue / 360.0f);
    h = h - std::floor(h);
    s = std::clamp(s * (1.0f + params.saturation), 0.0f, 1.0f);

    const float c = v * s;
    const float h6 = h * 6.0f;
    const float x = c * (1.0f - std::abs(std::fmod(h6, 2.0f) - 1.0f));
    const float m = v - c;
    if (h6 < 1.0f) {
        r = c;
        g = x;
        b = 0.0f;
    } else if (h6 < 2.0f) {
        r = x;
        g = c;
        b = 0.0f;
    } else if (h6 < 3.0f) {
        r = 0.0f;
        g = c;
        b = x;
    } else if (h6 < 4.0f) {
        r = 0.0f;
        g = x;
        b = c;
    } else if (h6 < 5.0f) {
        r = x;
        g = 0.0f;
        b = c;
    } else {
        r = c;
        g = 0.0f;
        b = x;
    }
    r += m;
    g += m;
    b += m;

    if (params.lightness > 0.0f) {
        r = std::lerp(r, 1.0f, params.lightness);
        g = std::lerp(g, 1.0f, params.lightness);
        b = std::lerp(b, 1.0f, params.lightness);
    } else if (params.lightness < 0.0f) {
        const float k = 1.0f + params.lightness;
        r *= k;
        g *= k;
        b *= k;
    }

    const float factor =
        params.contrast >= 0.0f ? 1.0f / std::max(1.0f - (params.contrast * 0.95f), 0.05f) : 1.0f + params.contrast;
    r = std::clamp(((r - 0.5f) * factor) + 0.5f, 0.0f, 1.0f);
    g = std::clamp(((g - 0.5f) * factor) + 0.5f, 0.0f, 1.0f);
    b = std::clamp(((b - 0.5f) * factor) + 0.5f, 0.0f, 1.0f);
    return Color::Srgb{.r = r, .g = g, .b = b, .a = color.a};
}

// Canvas units to canvas units, projectively: (xx x + xy y + x, yx x + yy y + y) / (wx x + wy y + w). The divisor
// stays above 0 over the box a transform lifts, a texel around included.
struct StrokeTransform {
    double xx{1.0};
    double xy{};
    double yx{};
    double yy{1.0};
    double x{};
    double y{};
    double wx{};
    double wy{};
    double w{1.0};

    bool operator==(const StrokeTransform&) const = default;
};

struct StrokeTransformPoint {
    double x;
    double y;
    bool operator==(const StrokeTransformPoint&) const = default;
};

// Bicubic Bezier warp patch: 4x4 row-major control points in canvas units.
// Corners: (0,0)=0, (0,3)=3, (3,3)=15, (3,0)=12. Edge tangent handles: 1,2, 7,11, 14,13, 8,4. Interior: 5,6,9,10.
struct StrokeBezierWarp {
    std::array<StrokeTransformPoint, 16> pts{};
    bool active{};

    bool operator==(const StrokeBezierWarp&) const = default;
};

[[nodiscard]] constexpr StrokeTransformPoint StrokeBezierWarpEval(const StrokeBezierWarp& warp, double u,
                                                                  double v) noexcept {
    const double iu = 1.0 - u;
    const double iv = 1.0 - v;
    const std::array<double, 4> bu = {iu * iu * iu, 3.0 * iu * iu * u, 3.0 * iu * u * u, u * u * u};
    const std::array<double, 4> bv = {iv * iv * iv, 3.0 * iv * iv * v, 3.0 * iv * v * v, v * v * v};
    double x = 0.0;
    double y = 0.0;
    for (std::size_t r = 0; r < 4; ++r) {
        for (std::size_t c = 0; c < 4; ++c) {
            const double w = bv[r] * bu[c];
            x += warp.pts[(r * 4) + c].x * w;
            y += warp.pts[(r * 4) + c].y * w;
        }
    }
    return StrokeTransformPoint{.x = x, .y = y};
}

[[nodiscard]] constexpr SelectionBounds StrokeBezierWarpBounds(const StrokeBezierWarp& warp) noexcept {
    SelectionBounds bounds{
        .minX = std::numeric_limits<double>::max(),
        .minY = std::numeric_limits<double>::max(),
        .maxX = std::numeric_limits<double>::lowest(),
        .maxY = std::numeric_limits<double>::lowest(),
    };
    // Convex hull property: all 16 control points strictly bound the bicubic Bezier surface.
    for (const StrokeTransformPoint& pt : warp.pts) {
        bounds.minX = std::min(bounds.minX, pt.x);
        bounds.minY = std::min(bounds.minY, pt.y);
        bounds.maxX = std::max(bounds.maxX, pt.x);
        bounds.maxY = std::max(bounds.maxY, pt.y);
    }
    return bounds;
}

[[nodiscard]] constexpr StrokeBezierWarp StrokeBezierWarpFromSamples(
    const std::array<StrokeTransformPoint, 16>& samples) noexcept {
    const auto fit1D = [](double q0, double q1, double q2, double q3, double& p0, double& p1, double& p2,
                          double& p3) noexcept {
        p0 = q0;
        p1 = ((-5.0 * q0) + (18.0 * q1) - (9.0 * q2) + (2.0 * q3)) / 6.0;
        p2 = ((2.0 * q0) - (9.0 * q1) + (18.0 * q2) - (5.0 * q3)) / 6.0;
        p3 = q3;
    };
    std::array<StrokeTransformPoint, 16> tmp{};
    for (std::size_t r = 0; r < 4; ++r) {
        const std::size_t i = r * 4;
        fit1D(samples[i].x, samples[i + 1].x, samples[i + 2].x, samples[i + 3].x, tmp[i].x, tmp[i + 1].x,
              tmp[i + 2].x, tmp[i + 3].x);
        fit1D(samples[i].y, samples[i + 1].y, samples[i + 2].y, samples[i + 3].y, tmp[i].y, tmp[i + 1].y,
              tmp[i + 2].y, tmp[i + 3].y);
    }
    StrokeBezierWarp warp{.pts = {}, .active = true};
    for (std::size_t c = 0; c < 4; ++c) {
        fit1D(tmp[c].x, tmp[c + 4].x, tmp[c + 8].x, tmp[c + 12].x, warp.pts[c].x, warp.pts[c + 4].x, warp.pts[c + 8].x,
              warp.pts[c + 12].x);
        fit1D(tmp[c].y, tmp[c + 4].y, tmp[c + 8].y, tmp[c + 12].y, warp.pts[c].y, warp.pts[c + 4].y, warp.pts[c + 8].y,
              warp.pts[c + 12].y);
    }
    return warp;
}

[[nodiscard]] constexpr StrokeBezierWarp StrokeBezierWarpFromTransform(const StrokeTransform& transform,
                                                                       const SelectionBounds& box) noexcept {
    StrokeBezierWarp warp{.pts = {}, .active = true};
    const double width = box.maxX - box.minX;
    const double height = box.maxY - box.minY;
    for (std::size_t r = 0; r < 4; ++r) {
        const double v = static_cast<double>(r) / 3.0;
        const double sy = box.minY + (v * height);
        for (std::size_t c = 0; c < 4; ++c) {
            const double u = static_cast<double>(c) / 3.0;
            const double sx = box.minX + (u * width);
            const double w = (transform.wx * sx) + (transform.wy * sy) + transform.w;
            warp.pts[(r * 4) + c] = StrokeTransformPoint{
                .x = ((transform.xx * sx) + (transform.xy * sy) + transform.x) / w,
                .y = ((transform.yx * sx) + (transform.yy * sy) + transform.y) / w,
            };
        }
    }
    return warp;
}

[[nodiscard]] constexpr StrokeTransformPoint StrokeTransformApply(const StrokeTransform& transform, double x,
                                                                  double y) noexcept {
    const double w = (transform.wx * x) + (transform.wy * y) + transform.w;
    return StrokeTransformPoint{
        .x = ((transform.xx * x) + (transform.xy * y) + transform.x) / w,
        .y = ((transform.yx * x) + (transform.yy * y) + transform.y) / w,
    };
}

// A transform's lifted tiles, the grid positions under the selection's bounds, fit in the dab buffer of one frame as
// two pages each.
constexpr std::size_t kStrokeTransformTilesMax = std::size_t{kStrokeDabMax} * 4;
// Every texel the lasso covers tests all of its edges.
constexpr std::size_t kStrokeLassoPointsMax = 4096;
// DIPs between a lasso's points.
constexpr double kStrokeLassoSpacing = 2.0;

[[nodiscard]] constexpr SelectionBounds StrokeTransformBounds(const StrokeTransform& transform,
                                                              const SelectionBounds& box) noexcept {
    SelectionBounds bounds{
        .minX = std::numeric_limits<double>::max(),
        .minY = std::numeric_limits<double>::max(),
        .maxX = std::numeric_limits<double>::lowest(),
        .maxY = std::numeric_limits<double>::lowest(),
    };
    // With the divisor above 0 over the box, its image is the convex quad of its corners'.
    for (const double x : {box.minX, box.maxX}) {
        for (const double y : {box.minY, box.maxY}) {
            const StrokeTransformPoint to = StrokeTransformApply(transform, x, y);
            bounds.minX = std::min(bounds.minX, to.x);
            bounds.minY = std::min(bounds.minY, to.y);
            bounds.maxX = std::max(bounds.maxX, to.x);
            bounds.maxY = std::max(bounds.maxY, to.y);
        }
    }
    return bounds;
}

// Mirrors StrokeDab in stroke.cs.hlsl. A rectangle when `width` is above 0, from (x, y), its edge antialiased.
struct StrokeDab {
    float x;      // canvas units from the stroke's origin tile, small enough for float wherever the stroke is
    float y;
    float radius; // the brush's stamp()
    float width;
    float height;
    MdslDab inputs;
    std::array<float, kMdslParamFloatsMax> params; // the brush's, at MdslParam::offset, with their inputs applied
};
static_assert(sizeof(StrokeDab) == 104);

struct StrokePoint {
    double x;    // canvas units
    double y;
    double time; // seconds, PointerEvent's
    float pressure;
    float tiltX; // PointerEvent's
    float tiltY;
};

// Packed 32-byte GPU liquify brush dab (mirrors LiquifyDab in liquify.cs.hlsl).
struct LiquifyDab {
    float x{};
    float y{};
    float dx{};
    float dy{};
    float radius{};
    float strength{};
    float hardness{};
    std::uint32_t mode{};
};
static_assert(sizeof(LiquifyDab) == 32);

constexpr std::size_t kLiquifyDabsMax = 4096;

struct StrokeBeginInfo {
    BrushState brush;
    Color::Srgb color; // Paint: the paint. Erase: how much of each channel goes, white for all of them
    StrokePoint point;
    float smoothing{};
    float smoothingTail{1.0f};
    Layer layer;
    std::vector<Layer> layers{}; // optional multi-layer target list (Transform); falls back to `{layer}` when empty
    CanvasView view;
    StrokeMode mode;
    BlendMode blendMode; // Paint only
    StrokeShape shape;
    std::uint32_t shader{}; // ToolsState::shaders, whose stamp() places the dabs and whose pipeline paints them
    LiquifyMode liquifyMode{LiquifyMode::Push};
    float liquifyRadius{kLiquifyRadiusDefault};
    float liquifyStrength{0.65f};
    float liquifyHardness{0.35f};
};

struct StrokeTile {
    TileKey key;
    std::uint64_t touched;    // Morton bits of the 32^2 blocks any dab reached, archived as history
    std::uint32_t firstDab;   // the dabs before it miss the tile
    TileAtlasCell cell;       // kTileAtlasCellInvalid while waiting for the tile to stream in
    TileAtlasCell backupCell; // the tile before the stroke, kTileAtlasCellClear when the stroke created it;
                              // kTileAtlasCellInvalid when waiting or the atlas was full
    std::uint16_t dirtyMinX;  // texels to recompute, max exclusive, empty when min >= max
    std::uint16_t dirtyMinY;
    std::uint16_t dirtyMaxX;
    std::uint16_t dirtyMaxY;
    bool backedUp;
};

constexpr std::uint32_t kStrokeTileInvalid = std::numeric_limits<std::uint32_t>::max();

// Sparse 8x8 Morton chunk indexing into StrokeState::tiles via TileBlockIndex(gx & 7, gy & 7).
struct StrokeTileChunk {
    std::uint64_t present{}; // bit i set: Morton slot i is present in StrokeState::tiles
    std::array<std::uint32_t, kTileAtlasBlocks> indices{};
};

[[nodiscard]] constexpr std::uint64_t StrokeChunkKey(Layer layer, TileGridPos gridPos) noexcept {
    constexpr std::uint64_t kAxisMask = (std::uint64_t{1} << 22) - 1;
    const auto cx = static_cast<std::uint64_t>(gridPos.x >> 3) & kAxisMask;
    const auto cy = static_cast<std::uint64_t>(gridPos.y >> 3) & kAxisMask;
    return (std::uint64_t{layer} << 44) | (cy << 22) | cx;
}

// The GPU recomputes every dirty texel from its tile's backup and all the dabs, so no temporary layer is
// needed, the opacity cap holds over existing paint and nothing accumulates in 8 bits.
struct StrokeState {
    std::vector<StrokeDab> dabs;
    std::vector<LiquifyDab> liquifyDabs;
    std::vector<StrokeTile> tiles;
    std::vector<std::uint64_t> tileChunkKeys; // parallel to tileChunks: StrokeChunkKey(layer, gridPos)
    std::vector<StrokeTileChunk> tileChunks;  // 8x8 Morton chunks for O(1) TileKey -> tiles[] lookup
    std::vector<Layer> layers;                // target layers for multi-layer strokes (Transform); always non-empty
    std::vector<RulerSymmetryTransform> symmetries; // active symmetry transforms captured at StrokeBegin
    std::vector<std::pair<double, double>> polygon; // primary contour vertices in canvas units when symmetries active
    BrushState brush;                             // as the stroke began
    std::array<float, kMdslCurveFloats> curves{}; // brush's, baked
    Color::Srgb color;
    StrokePoint first;                            // the first input point
    StrokePoint last;                             // the last point stepped to
    StrokePoint filtered;                         // the last input point after smoothing's low-pass filter
    StrokePoint tail;                             // the last raw input point
    std::array<StrokePoint, 3> knots{};           // the last Catmull-Rom knots, up to knotCount
    MdslDab inputs;                               // at `last`
    MdslDab fillInputs;                           // latest local peaks of packet axes for FillRect / FillLasso
    SelectionBounds selectionBefore;              // a stroke of the selection's mask, transform, or color adjust
    StrokeTransform transform;                    // Transform: where the pixels lifted from under selectionBefore go
    StrokeTransform transformApplied;             // Transform: last transform touched on tiles (synced per render)
    StrokeBezierWarp warp;                        // Transform: optional 4x4 bicubic Bezier warp
    StrokeBezierWarp warpApplied;                 // Transform: last Bezier warp touched on tiles (synced per render)
    ColorAdjustParams colorAdjust;                // ColorAdjust: live hue/saturation/contrast & levels parameters
    float toNextDab{};                            // canvas units along the path
    float smoothing{};                            // as StrokeBeginInfo's
    float smoothingTail{1.0f};                    // as StrokeBeginInfo's
    std::uint32_t seed{};                         // MdslDab::random's, a new one each stroke
    std::uint32_t stamps{};                       // placed, dropped ones included
    TileGridPos origin;            // the tile of the first point, the dabs and the GPU work relative to it
    Layer layer{};
    Canvas canvas{kCanvasInvalid}; // kCanvasInvalid: no stroke
    CanvasView view{kCanvasViewInvalid};
    StrokeMode mode{};
    BlendMode blendMode{};
    StrokeShape shape{};
    LiquifyMode liquifyMode{LiquifyMode::Push};
    float liquifyRadius{kLiquifyRadiusDefault};
    float liquifyStrength{0.65f};
    float liquifyHardness{0.35f};
    std::uint8_t knotCount{};
    std::uint32_t shader{};   // as StrokeBeginInfo's
    std::uint32_t endFrame{}; // gAppState.frame when it ended
    bool ended{};             // the GPU records what is left, then StrokeUpdate frees the backups
    bool discard{};           // ended having put every tile back: freed without a history record
    bool transformDirty{};    // Transform: `transform` changed since `transformApplied` was touched on tiles
};

// Whatever stamp() returns, a stamp stays within these, so a broken brush cannot touch every tile or place a stamp at
// every texel. Canvas units.
constexpr float kStrokeStampRadiusMax = 1024.0f;
constexpr float kStrokeStampSpacingMin = 0.25f;
constexpr float kStrokeStampOffsetMax = 1024.0f; // on each axis

struct StrokeStamp {
    std::array<float, kMdslParamFloatsMax> params; // as StrokeDab::params
    float radius;
    float spacing;
    float offsetX; // from the point on the path, canvas units
    float offsetY;
};

// Canvas units per second at which BrushInput::Speed reaches 1.
constexpr float kStrokeSpeedFull = 4000.0f;
// Seconds over which MdslDab::velocity follows the pen, so it does not jump with every input point.
constexpr double kStrokeVelocitySmoothing = 0.03;

// Updates `peak` with the latest local extremum of each dynamic packet axis (pressure, tiltX, tiltY, velocity) for
// shapes that cannot stream per-dab pen updates (FillRect, FillLasso). Pressure uses value > prev; signed tilt uses
// |value| > |prev| (neutral at 0); velocity uses speed > prev speed.
inline void StrokeFillInputsUpdate(MdslDab& peak, const MdslDab& prev, const MdslDab& curr) noexcept {
    if (curr.pressure > prev.pressure) {
        peak.pressure = curr.pressure;
    }
    if (std::abs(curr.tiltX) > std::abs(prev.tiltX)) {
        peak.tiltX = curr.tiltX;
    }
    if (std::abs(curr.tiltY) > std::abs(prev.tiltY)) {
        peak.tiltY = curr.tiltY;
    }
    if (std::hypot(curr.velocityX, curr.velocityY) > std::hypot(prev.velocityX, prev.velocityY)) {
        peak.velocityX = curr.velocityX;
        peak.velocityY = curr.velocityY;
    }
    peak.directionX = curr.directionX;
    peak.directionY = curr.directionY;
    peak.along = curr.along;
    peak.time = curr.time;
}

// The stamp `brush` places with `inputs`: its params with their inputs applied, then `source`'s stamp() on them,
// reading `curves`, its curves baked. `brush` follows `source`'s params.
StrokeStamp StrokeStampAt(const MdslBrush& source, const BrushState& brush,
                          std::span<const float, kMdslCurveFloats> curves, const MdslDab& inputs) noexcept;

// Centripetal Catmull-Rom (alpha = 0.5) on [p1, p2] at `t` in 0..1, its tangents scaled by `tension` in 0..1 (0 is the
// straight segment from p1 to p2, 1 the full spline).
[[nodiscard]] inline StrokePoint StrokeCatmullRomAt(const StrokePoint& p0, const StrokePoint& p1, const StrokePoint& p2,
                                                    const StrokePoint& p3, double t, float tension = 1.0f) noexcept {
    const double u = std::clamp(t, 0.0, 1.0);
    const double dx = p2.x - p1.x;
    const double dy = p2.y - p1.y;
    const double d01 = std::sqrt(std::hypot(p1.x - p0.x, p1.y - p0.y));
    const double d12 = std::sqrt(std::hypot(dx, dy));
    const double d23 = std::sqrt(std::hypot(p3.x - p2.x, p3.y - p2.y));
    double m1x = dx;
    double m1y = dy;
    if (d01 > 1e-6 && d12 > 1e-6) {
        const double w0 = (d12 * d12) / (d01 * (d01 + d12));
        const double w1 = d01 / (d01 + d12);
        m1x = (w0 * (p1.x - p0.x)) + (w1 * dx);
        m1y = (w0 * (p1.y - p0.y)) + (w1 * dy);
    }
    double m2x = dx;
    double m2y = dy;
    if (d12 > 1e-6 && d23 > 1e-6) {
        const double w1 = d23 / (d12 + d23);
        const double w2 = (d12 * d12) / (d23 * (d12 + d23));
        m2x = (w1 * dx) + (w2 * (p3.x - p2.x));
        m2y = (w1 * dy) + (w2 * (p3.y - p2.y));
    }
    const double s = std::clamp(static_cast<double>(tension), 0.0, 1.0);
    const double t1x = std::lerp(dx, m1x, s);
    const double t1y = std::lerp(dy, m1y, s);
    const double t2x = std::lerp(dx, m2x, s);
    const double t2y = std::lerp(dy, m2y, s);
    const double u2 = u * u;
    const double u3 = u2 * u;
    const double h00 = (2.0 * u3) - (3.0 * u2) + 1.0;
    const double h10 = u3 - (2.0 * u2) + u;
    const double h01 = (-2.0 * u3) + (3.0 * u2);
    const double h11 = u3 - u2;
    const auto at = static_cast<float>(u);
    return StrokePoint{
        .x = (h00 * p1.x) + (h10 * t1x) + (h01 * p2.x) + (h11 * t2x),
        .y = (h00 * p1.y) + (h10 * t1y) + (h01 * p2.y) + (h11 * t2y),
        .time = std::lerp(p1.time, p2.time, u),
        .pressure = std::lerp(p1.pressure, p2.pressure, at),
        .tiltX = std::lerp(p1.tiltX, p2.tiltX, at),
        .tiltY = std::lerp(p1.tiltY, p2.tiltY, at),
    };
}

// Extrapolates the final spline segment [p1, p2] past p0 with zero curvature at p2 (m2 = 1.5 * (p2 - p1) - 0.5 * m1):
// position stops at `t * tail` along the curve, while time, pressure and tilt lerp across the full 0..1 `t` to `p2`.
[[nodiscard]] inline StrokePoint StrokeCatmullRomTailAt(const StrokePoint& p0, const StrokePoint& p1,
                                                        const StrokePoint& p2, double t, float tail,
                                                        float tension = 1.0f) noexcept {
    const double s = std::clamp(t, 0.0, 1.0);
    const double u = s * std::clamp(static_cast<double>(tail), 0.0, 1.0);
    const double dx = p2.x - p1.x;
    const double dy = p2.y - p1.y;
    const double d01 = std::sqrt(std::hypot(p1.x - p0.x, p1.y - p0.y));
    const double d12 = std::sqrt(std::hypot(dx, dy));
    double m1x = dx;
    double m1y = dy;
    if (d01 > 1e-6 && d12 > 1e-6) {
        const double w0 = (d12 * d12) / (d01 * (d01 + d12));
        const double w1 = d01 / (d01 + d12);
        m1x = (w0 * (p1.x - p0.x)) + (w1 * dx);
        m1y = (w0 * (p1.y - p0.y)) + (w1 * dy);
    }
    const double m2x = (1.5 * dx) - (0.5 * m1x);
    const double m2y = (1.5 * dy) - (0.5 * m1y);
    const double k = std::clamp(static_cast<double>(tension), 0.0, 1.0);
    const double t1x = std::lerp(dx, m1x, k);
    const double t1y = std::lerp(dy, m1y, k);
    const double t2x = std::lerp(dx, m2x, k);
    const double t2y = std::lerp(dy, m2y, k);
    const double u2 = u * u;
    const double u3 = u2 * u;
    const double h00 = (2.0 * u3) - (3.0 * u2) + 1.0;
    const double h10 = u3 - (2.0 * u2) + u;
    const double h01 = (-2.0 * u3) + (3.0 * u2);
    const double h11 = u3 - u2;
    const auto at = static_cast<float>(s);
    return StrokePoint{
        .x = (h00 * p1.x) + (h10 * t1x) + (h01 * p2.x) + (h11 * t2x),
        .y = (h00 * p1.y) + (h10 * t1y) + (h01 * p2.y) + (h11 * t2y),
        .time = std::lerp(p1.time, p2.time, s),
        .pressure = std::lerp(p1.pressure, p2.pressure, at),
        .tiltX = std::lerp(p1.tiltX, p2.tiltX, at),
        .tiltY = std::lerp(p1.tiltY, p2.tiltY, at),
    };
}

// The GPU has a backup or dirty texels to record.
[[nodiscard]] constexpr bool StrokeTilePending(const StrokeTile& tile) noexcept {
    return tile.backupCell != kTileAtlasCellInvalid && (!tile.backedUp || tile.dirtyMinX < tile.dirtyMaxX);
}

// Index into `stroke.tiles` for the level-0 tile `key`, or kStrokeTileInvalid when not in the stroke.
[[nodiscard]] inline std::uint32_t StrokeTileFindIndex(const StrokeState& stroke, TileKey key) noexcept {
    const TileGridPos gridPos = TileKeyGridPos(key);
    const std::uint64_t chunkKey = StrokeChunkKey(TileKeyLayer(key), gridPos);
    for (std::size_t i = 0; i < stroke.tileChunkKeys.size(); ++i) {
        if (stroke.tileChunkKeys[i] == chunkKey) {
            const std::uint8_t slot =
                TileBlockIndex(static_cast<std::uint32_t>(gridPos.x & 7), static_cast<std::uint32_t>(gridPos.y & 7));
            const StrokeTileChunk& chunk = stroke.tileChunks[i];
            return ((chunk.present >> slot) & 1u) != 0 ? chunk.indices[slot] : kStrokeTileInvalid;
        }
    }
    return kStrokeTileInvalid;
}

// The tile is in the stroke, or is a level 1-3 tile of one that is: those follow its paint, see RecordStroke.
[[nodiscard]] inline bool StrokeHasTile(const StrokeState& stroke, Canvas canvas, TileKey key) noexcept {
    return stroke.canvas == canvas && StrokeTileFindIndex(stroke, TileKeyWithMip(key, 0)) != kStrokeTileInvalid;
}

// Edits the tiles of `layer` and deletes their level 1-3 tiles. Paint, Replace and Exclude create the tiles missing
// under the stroke while atlas cells can be taken; Erase and Intersect skip them. Replace and Intersect also take in
// every tile the layer has, so what no dab covers is cleared. A tile not streamed in waits for it and joins late. A
// Rect stroke has no dab until StrokeTo. A Transform takes in the tiles of `layer` and of the selection under the
// selection's bounds, and starts where they are.
void StrokeBegin(const StrokeBeginInfo& beginInfo) noexcept;
void StrokeTo(StrokePoint point) noexcept;
// Replaces an active Lasso selection's vertices with a 4-corner quadrilateral (used for perspective-plane box
// selection), recomputing both previous and new tiles cleanly.
void StrokeQuadTo(std::span<const std::pair<double, double>, 4> corners) noexcept;
// A Transform's pixels go where `transform` puts them; where they were and where they go are recomputed, creating the
// tiles missing there.
void StrokeTransformTo(const StrokeTransform& transform) noexcept;
// Updates a Transform stroke's bicubic Bezier warp (when `warp.active` is true, overrides the homography in the
// transform compute shader).
void StrokeWarpTo(const StrokeBezierWarp& warp) noexcept;
// A ColorAdjust stroke recomputes every lifted tile from its backup with `params`.
void StrokeColorAdjustTo(const ColorAdjustParams& params) noexcept;
void StrokeEnd() noexcept;
// Once per update, after the frame's visible tiles are marked: attaches the waiting tiles that streamed in and
// keeps the others wanted. Once the GPU recorded all of an ended stroke, its backups become a history record and it
// is freed; what waiting tiles missed is dropped if they take too long.
void StrokeUpdate() noexcept;
// Frees the stroke now, whatever the GPU has not recorded yet is lost, and records no history.
void StrokeRelease() noexcept;

} // namespace Midori
