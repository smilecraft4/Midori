#include "atlas.hlsli"
#include "blend.hlsli"

// One UAV per atlas, volatile like the tile pipeline's SRVs; then the brush's textures, kMdslTexturesMax of them.
#define STROKE_ROOT_SIGNATURE                                                                          \
    "RootConstants(num32BitConstants = 17, b0),"                                                       \
    "SRV(t0),"                                                                                         \
    "DescriptorTable(UAV(u0, numDescriptors = 256, flags = DESCRIPTORS_VOLATILE)),"                    \
    "CBV(b1),"                                                                                         \
    "DescriptorTable(SRV(t1, numDescriptors = 4, flags = DESCRIPTORS_VOLATILE)),"                      \
    "DescriptorTable(UAV(u0, space = 1, numDescriptors = 32, flags = DESCRIPTORS_VOLATILE)),"          \
    "StaticSampler(s0, filter = FILTER_MIN_MAG_MIP_LINEAR, addressU = TEXTURE_ADDRESS_WRAP, "          \
    "addressV = TEXTURE_ADDRESS_WRAP)"

static const uint kStrokeGroupSize = 8;
// StrokeMode in stroke.hpp.
static const uint kStrokePaint = 0;
static const uint kStrokeErase = 1;
static const uint kStrokeReplace = 2;
static const uint kStrokeIntersect = 3;
static const uint kStrokeExclude = 4;
// maskPage: nothing selected anywhere, so nothing clips; or nothing selected in this tile.
static const uint kStrokeMaskNone = 0xFFFFFFFF;
static const uint kStrokeMaskEmpty = 0xFFFFFFFE;
// StrokeShape in stroke.hpp.
static const uint kStrokeBrush = 0;
static const uint kStrokeRect = 1;
static const uint kStrokeLasso = 2;
static const uint kStrokeFillRect = 4;
static const uint kStrokeFillLasso = 5;

// StrokeDab in stroke.hpp, its inputs MdslDab in mdsl.hpp.
struct StrokeDab {
    float2 pos;
    float radius;
    float width; // a rectangle from pos when above 0
    float height;
    float pressure;
    float2 tilt;
    float2 velocity;
    float2 direction;
    float random;
    float along;
    float time;
    float params[11]; // kMdslParamFloatsMax in mdsl.hpp
};

// The brush's, the same for the whole stroke. Mirrors StrokeBrushConstants in win32_graphics.cpp.
static const uint kBrushCurveSamples = 64; // kCurveSamples in curve.hpp
cbuffer Brush : register(b1) {
    int2 strokeOrigin;      // the tile the stroke's coordinates are relative to
    uint brushTextures;     // one bit per texture that has an image
    uint brushPad;
    float4 brushCurves[64]; // kMdslCurveFloats / 4, kBrushCurveSamples per curve
};

Texture2D<float4> brushTextureMaps[4] : register(t1); // kMdslTexturesMax in mdsl.hpp
SamplerState brushSampler : register(s0);

// Mirrors CurveSample in curve.hpp.
float BrushCurve(uint c, float x) {
    const float t = saturate(x) * (kBrushCurveSamples - 1);
    const uint i = min((uint)t, kBrushCurveSamples - 2);
    const uint at = c * kBrushCurveSamples + i;
    const float a = brushCurves[at >> 2][at & 3];
    const float b = brushCurves[(at + 1) >> 2][(at + 1) & 3];
    return lerp(a, b, t - i);
}

// Straight, repeating every 1, at the mip level matching the stamp's 2 * radius footprint shifted by `bias`. A
// texture without an image is white.
float4 BrushTexture(uint t, float2 uv, float radius = 0.0, float bias = 0.0) {
    if ((brushTextures & (1u << t)) == 0) {
        return 1.0;
    }
    uint width = 1;
    uint height = 1;
    uint levels = 1;
    brushTextureMaps[t].GetDimensions(0, width, height, levels);
    const float lod = radius > 0.0 ? max(log2(max((float)max(width, height), 1.0) / (radius * 2.0)) + bias, 0.0) : 0.0;
    return brushTextureMaps[t].SampleLevel(brushSampler, uv, lod);
}

// Paint, PaintMake and BrushPaint: the brush's, translated from its mdsl at runtime.
#include "brush.hlsli"

cbuffer Stroke : register(b0) {
    float4 color; // straight; Erase: how much of each channel goes, times its alpha
    int2 tileGridPos; // relative to the stroke's origin tile, like the dabs
    uint2 rectOrigin;
    uint dstPage;
    uint srcPage; // the tile before the stroke
    uint dabFirst;
    uint dabEnd;
    uint blendMode;
    uint mode;
    uint maskPage; // the selection's mask at this tile, coverage in alpha
    uint shape;
    uint isSelection; // 1: dstPage and srcPage live in selectionPools (R8)
};

StructuredBuffer<StrokeDab> dabs : register(t0);
RWTexture2DArray<float4> tilePools[kTileAtlasMax] : register(u0);
RWTexture2DArray<float> selectionPools[kSelectionAtlasMax] : register(u0, space1);

// How much of the texel around `pos` the rectangle covers, along each axis.
float RectMask(StrokeDab dab, float2 pos) {
    const float2 cover = saturate(min(pos + 0.5, dab.pos + float2(dab.width, dab.height)) - max(pos - 0.5, dab.pos));
    return cover.x * cover.y;
}

// Nonzero winding number of `pos` against the closed contour dabs[start, end).
int ContourWinding(float2 pos, uint start, uint end) {
    int winding = 0;
    float2 a = dabs[end - 1].pos;
    for (uint i = start; i < end; ++i) {
        const float2 b = dabs[i].pos;
        if (a.y <= pos.y) {
            if (b.y > pos.y) {
                const float2 ab = b - a;
                if (ab.x * (pos.y - a.y) - (pos.x - a.x) * ab.y > 0.0) {
                    ++winding;
                }
            }
        } else if (b.y <= pos.y) {
            const float2 ab = b - a;
            if (ab.x * (pos.y - a.y) - (pos.x - a.x) * ab.y < 0.0) {
                --winding;
            }
        }
        a = b;
    }
    return winding;
}

// True when the nearest point `q` on edge `ab` lies on an interior self-overlapping edge (both sides have nonzero
// winding) rather than a true outer boundary of the filled contour.
bool IsInteriorEdge(float2 pos, float2 q, float2 ab, uint start, uint end) {
    const float2 delta = q - pos;
    const float dist = length(delta);
    if (dist > 1e-4) {
        return ContourWinding(q + (delta / dist) * 0.25, start, end) != 0;
    }
    const float len = length(ab);
    if (len <= 1e-6) {
        return true;
    }
    const float2 n = float2(-ab.y, ab.x) / len;
    return ContourWinding(q + n * 0.25, start, end) != 0 && ContourWinding(q - n * 0.25, start, end) != 0;
}

// One or more closed polygons in dabs[0, dabEnd), where a vertex with radius > 0.5 starts a new contour: inside by the
// nonzero winding rule, its outer boundary antialiased by the distance to it (ignoring interior self-overlap edges).
float LassoMask(float2 pos) {
    if (dabEnd < 3) {
        return 0.0;
    }
    float bestCoverage = 0.0;
    uint start = 0;
    while (start < dabEnd) {
        uint end = start + 1;
        while (end < dabEnd && dabs[end].radius <= 0.5) {
            ++end;
        }
        if (end - start >= 3) {
            int winding = 0;
            // Coverage saturates at distance >= 0.5, so edges outside a 0.5-texel margin never affect AA.
            float best = 0.25;
            float2 bestQ = pos;
            float2 bestAb = float2(1.0, 0.0);
            float2 a = dabs[end - 1].pos;
            for (uint i = start; i < end; ++i) {
                const float2 b = dabs[i].pos;
                const float minY = min(a.y, b.y);
                const float maxY = max(a.y, b.y);
                if (pos.y >= minY - 0.5 && pos.y <= maxY + 0.5) {
                    const float2 ab = b - a;
                    if (a.y <= pos.y) {
                        if (b.y > pos.y && (ab.x * (pos.y - a.y) - (pos.x - a.x) * ab.y) > 0.0) {
                            ++winding;
                        }
                    } else if (b.y <= pos.y && (ab.x * (pos.y - a.y) - (pos.x - a.x) * ab.y) < 0.0) {
                        --winding;
                    }
                    if (pos.x >= min(a.x, b.x) - 0.5 && pos.x <= max(a.x, b.x) + 0.5) {
                        const float t = saturate(dot(pos - a, ab) / max(dot(ab, ab), 1e-12));
                        const float2 q = a + t * ab;
                        const float2 to = pos - q;
                        const float d2 = dot(to, to);
                        if (d2 < best) {
                            best = d2;
                            bestQ = q;
                            bestAb = ab;
                        }
                    }
                }
                a = b;
            }
            float dist = sqrt(best);
            if (winding != 0 && dist < 0.5 && IsInteriorEdge(pos, bestQ, bestAb, start, end)) {
                // Nearest edge is an interior overlap; find the nearest true boundary edge within 0.5 texels.
                float boundaryBest = 0.25;
                a = dabs[end - 1].pos;
                for (uint i = start; i < end; ++i) {
                    const float2 b = dabs[i].pos;
                    if (pos.y >= min(a.y, b.y) - 0.5 && pos.y <= max(a.y, b.y) + 0.5
                        && pos.x >= min(a.x, b.x) - 0.5 && pos.x <= max(a.x, b.x) + 0.5) {
                        const float2 ab = b - a;
                        const float t = saturate(dot(pos - a, ab) / max(dot(ab, ab), 1e-12));
                        const float2 q = a + t * ab;
                        const float2 to = pos - q;
                        const float d2 = dot(to, to);
                        if (d2 < boundaryBest && !IsInteriorEdge(pos, q, ab, start, end)) {
                            boundaryBest = d2;
                        }
                    }
                    a = b;
                }
                dist = sqrt(boundaryBest);
            }
            bestCoverage = max(bestCoverage, saturate(0.5 + (winding != 0 ? dist : -dist)));
        }
        start = end;
    }
    return bestCoverage;
}

// The union signed distance from `pos` to one or more closed polygons in dabs[1, dabEnd) (radius > 0.5 starts a new
// contour), positive inside by the nonzero winding rule; `nearest` is the closest point on the winning outer boundary
// (ignoring interior self-overlap edges within `maxInside`).
float FillDistance(float2 pos, float maxInside, out float2 nearest) {
    float bestSigned = -1e30;
    nearest = pos;
    const float maxInsideSq = maxInside * maxInside;
    uint start = 1;
    while (start < dabEnd) {
        uint end = start + 1;
        while (end < dabEnd && dabs[end].radius <= 0.5) {
            ++end;
        }
        if (end - start >= 3) {
            int winding = 0;
            float best = 1e30;
            float2 contourNearest = pos;
            float2 bestAb = float2(1.0, 0.0);
            float2 a = dabs[end - 1].pos;
            for (uint i = start; i < end; ++i) {
                const float2 b = dabs[i].pos;
                const float2 ab = b - a;
                const float side = ab.x * (pos.y - a.y) - (pos.x - a.x) * ab.y;
                if (a.y <= pos.y) {
                    if (b.y > pos.y && side > 0.0) {
                        ++winding;
                    }
                } else if (b.y <= pos.y && side < 0.0) {
                    --winding;
                }
                const float2 q = a + saturate(dot(pos - a, ab) / max(dot(ab, ab), 1e-12)) * ab;
                const float2 to = pos - q;
                const float d2 = dot(to, to);
                if (d2 < best) {
                    best = d2;
                    contourNearest = q;
                    bestAb = ab;
                }
                a = b;
            }
            if (winding != 0 && best < maxInsideSq && IsInteriorEdge(pos, contourNearest, bestAb, start, end)) {
                // Nearest edge is an interior overlap; find the nearest true boundary edge within `maxInside`.
                best = maxInsideSq;
                contourNearest = pos;
                a = dabs[end - 1].pos;
                for (uint i = start; i < end; ++i) {
                    const float2 b = dabs[i].pos;
                    const float2 ab = b - a;
                    const float2 q = a + saturate(dot(pos - a, ab) / max(dot(ab, ab), 1e-12)) * ab;
                    const float2 to = pos - q;
                    const float d2 = dot(to, to);
                    if (d2 < best && !IsInteriorEdge(pos, q, ab, start, end)) {
                        best = d2;
                        contourNearest = q;
                    }
                    a = b;
                }
            }
            const float signedDist = winding != 0 ? sqrt(best) : -sqrt(best);
            if (signedDist > bestSigned) {
                bestSigned = signedDist;
                nearest = contourNearest;
            }
        }
        start = end;
    }
    return bestSigned;
}

// The brush once per texel over the polygon, like a stamp stretched to the shape: `local` points out to the nearest
// edge, its length 1 on the edge and 0 the stamp's radius in, so the brush's falloff runs along the edge and its middle
// fills the inside.
float4 FillPaint(float2 pos, float2 canvasPos) {
    const StrokeDab dab = dabs[0];
    if (dabEnd < 4 || dab.radius <= 0.0) {
        return 0.0;
    }
    float2 nearest;
    const float inside = FillDistance(pos, dab.radius, nearest);
    const float gap = abs(inside);
    float2 outward = float2(1.0, 0.0);
    if (gap > 1e-4) {
        outward = (inside > 0.0 ? nearest - pos : pos - nearest) / gap;
    }
    const float2 local = outward * max(1.0 - inside / dab.radius, 0.0);
    // The inputs in the order of kInputs in mdsl.cpp.
    const Paint stamp = BrushPaint(local, dab.radius, color, dab.pressure, dab.tilt, canvasPos, dab.velocity,
                                   dab.direction, dab.random, dab.along, dab.time, dab.params);
    return float4(saturate(stamp.color), 1.0) * saturate(stamp.opacity) * saturate(stamp.amount);
}

// A brush compiled at runtime takes the build's root signature.
#ifndef MIDORI_RUNTIME
[RootSignature(STROKE_ROOT_SIGNATURE)]
#endif
[numthreads(kStrokeGroupSize, kStrokeGroupSize, 1)]
void CSMain(uint2 id : SV_DispatchThreadID) {
    const uint2 texel = rectOrigin + id;
    if (any(texel >= kTileTexels)) {
        return;
    }
    const float2 pos = float2(tileGridPos) * kTileTexels + float2(texel) + 0.5;
    const float2 canvasPos = float2(strokeOrigin) * kTileTexels + pos;

    // Each stamp pulls the paint toward its color at its opacity by its amount and never past that opacity, so a
    // constant opacity caps the stroke like Photoshop's and a varying one only ever darkens. A brush only reaches a
    // texel past its stamp's radius, where the CPU marked the tiles dirty, and saturating its result keeps a NaN out.
    float4 paint = 0.0; // premultiplied by its coverage, not yet by the stroke color's alpha
    if (shape == kStrokeLasso || (shape == kStrokeRect && dabEnd >= 3 && dabs[0].width <= 0.0)) {
        const float coverage = LassoMask(pos);
        paint = float4(color.rgb * coverage, coverage);
    } else if (shape == kStrokeFillRect || shape == kStrokeFillLasso) {
        paint = FillPaint(pos, canvasPos);
    } else {
        for (uint i = dabFirst; i < dabEnd; ++i) {
            const StrokeDab dab = dabs[i];
            Paint stamp;
            if (dab.width > 0.0) {
                stamp = PaintMake(color.rgb, RectMask(dab, pos), 1.0);
            } else if (dab.radius > 0.0 && distance(pos, dab.pos) < dab.radius + 1.0) {
                // The inputs in the order of kInputs in mdsl.cpp.
                stamp = BrushPaint((pos - dab.pos) / dab.radius, dab.radius, color, dab.pressure, dab.tilt, canvasPos,
                                   dab.velocity, dab.direction, dab.random, dab.along, dab.time, dab.params);
            } else {
                continue;
            }
            const float opacity = saturate(stamp.opacity);
            if (paint.a < opacity) {
                paint = lerp(paint, float4(saturate(stamp.color), 1.0) * opacity, saturate(stamp.amount));
            }
        }
    }
    if (maskPage == kStrokeMaskEmpty) {
        paint = 0.0;
    } else if (maskPage != kStrokeMaskNone) {
        paint *= selectionPools[SelectionPageAtlas(maskPage)][uint3(texel, SelectionPageSlice(maskPage))];
    }
    const float coverage = paint.a;
    float4 below;
    if (isSelection != 0) {
        const float v = selectionPools[SelectionPageAtlas(srcPage)][uint3(texel, SelectionPageSlice(srcPage))];
        below = float4(v, v, v, v);
    } else {
        below = tilePools[TileAtlasPageAtlas(srcPage)][uint3(texel, TileAtlasPageSlice(srcPage))];
    }
    const float4 src = paint * color.a;
    float4 result = Blend(below, src, blendMode);
    if (mode == kStrokeErase) {
        result = Blend(below, src, kBlendErase);
    } else if (mode == kStrokeReplace) {
        result = src;
    } else if (mode == kStrokeIntersect) {
        result = below * coverage;
    } else if (mode == kStrokeExclude) {
        result = below + src - 2.0 * below * src;
    }
    if (isSelection != 0) {
        selectionPools[SelectionPageAtlas(dstPage)][uint3(texel, SelectionPageSlice(dstPage))] = result.a;
    } else {
        tilePools[TileAtlasPageAtlas(dstPage)][uint3(texel, TileAtlasPageSlice(dstPage))] = result;
    }
}
