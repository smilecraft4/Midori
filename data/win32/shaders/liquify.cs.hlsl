#include "atlas.hlsli"

#define LIQUIFY_ROOT_SIGNATURE                                                                         \
    "RootConstants(num32BitConstants = 12, b0),"                                                       \
    "SRV(t0),"                                                                                         \
    "SRV(t1),"                                                                                         \
    "DescriptorTable(UAV(u0, numDescriptors = 256, flags = DESCRIPTORS_VOLATILE)),"                    \
    "DescriptorTable(UAV(u0, space = 1, numDescriptors = 32, flags = DESCRIPTORS_VOLATILE))"

static const uint kLiquifyGroupSize = 8;
static const uint kLiquifyPageNone = 0xFFFFFFFF;

struct LiquifyDab {
    float2 pos;
    float2 delta;
    float radius;
    float strength;
    float hardness;
    uint mode; // 0 = Push, 1 = Bloat, 2 = Pinch, 3 = TwirlCw, 4 = TwirlCcw
};

cbuffer Liquify : register(b0) {
    uint dstPage;
    uint srcPage;
    uint dabCount;
    uint hasSelection;
    int2 tileGridPos;
    int2 tableOrigin;
    uint2 tableSize;
    uint2 rectOrigin;
};

StructuredBuffer<uint2> table : register(t0);
StructuredBuffer<LiquifyDab> dabs : register(t1);
RWTexture2DArray<float4> tilePools[kTileAtlasMax] : register(u0);
RWTexture2DArray<float> selectionPools[kSelectionAtlasMax] : register(u0, space1);

float4 LoadTile(uint page, uint2 texel) {
    return tilePools[TileAtlasPageAtlas(page)][uint3(texel, TileAtlasPageSlice(page))];
}

float LoadSelection(uint page, uint2 texel) {
    return selectionPools[SelectionPageAtlas(page)][uint3(texel, SelectionPageSlice(page))];
}

uint2 Pages(int2 texel) {
    const int2 grid = (texel >> 8) - tableOrigin;
    if (any(grid < 0) || any(grid >= int2(tableSize))) {
        return uint2(kLiquifyPageNone, kLiquifyPageNone);
    }
    return table[uint(grid.y) * tableSize.x + uint(grid.x)];
}

float4 SampleLayer(int2 texel) {
    const uint2 pages = Pages(texel);
    if (pages.x == kLiquifyPageNone) {
        return 0.0;
    }
    return LoadTile(pages.x, uint2(texel & 255));
}

[RootSignature(LIQUIFY_ROOT_SIGNATURE)]
[numthreads(kLiquifyGroupSize, kLiquifyGroupSize, 1)]
void CSMain(uint3 dispatchId : SV_DispatchThreadID) {
    const uint2 texel = rectOrigin + dispatchId.xy;
    if (any(texel >= 256)) {
        return;
    }

    const int2 canvasTexel = tileGridPos * 256 + int2(texel);
    const float4 orig = srcPage == kLiquifyPageNone ? 0.0 : LoadTile(srcPage, texel);
    float mask = 1.0;
    if (hasSelection != 0) {
        const uint2 p0 = Pages(canvasTexel);
        mask = p0.y == kLiquifyPageNone ? 0.0 : LoadSelection(p0.y, texel);
        if (mask <= 0.0) {
            tilePools[TileAtlasPageAtlas(dstPage)][uint3(texel, TileAtlasPageSlice(dstPage))] = orig;
            return;
        }
    }

    float2 p = float2(canvasTexel) + 0.5;
    for (int i = int(dabCount) - 1; i >= 0; --i) {
        const LiquifyDab dab = dabs[uint(i)];
        const float2 rel = p - dab.pos;
        const float R = max(dab.radius, 1.0);
        const float r2 = dot(rel, rel);
        if (r2 >= R * R) {
            continue;
        }
        const float rNorm = sqrt(r2) / R;
        const float t = saturate((rNorm - dab.hardness) / max(1.0 - dab.hardness, 1e-4));
        const float w = 1.0 - (t * t * (3.0 - 2.0 * t));
        if (dab.mode == 0) {
            // Push / Forward Warp
            p -= dab.delta * w;
        } else if (dab.mode == 1) {
            // Bloat
            p -= rel * (w * dab.strength * 0.35);
        } else if (dab.mode == 2) {
            // Pinch
            p += rel * (w * dab.strength * 0.35);
        } else {
            // Twirl CW (3) / CCW (4)
            const float sign = dab.mode == 3 ? -1.0 : 1.0;
            const float ang = sign * w * dab.strength * 0.45;
            const float ca = cos(ang);
            const float sa = sin(ang);
            p = dab.pos + float2(rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca);
        }
    }

    // Bilinear sample from the original backup layer.
    const float2 s = p - 0.5;
    const int2 base = int2(floor(s));
    const float2 f = s - float2(base);
    const float4 c00 = SampleLayer(base);
    const float4 c10 = SampleLayer(base + int2(1, 0));
    const float4 c01 = SampleLayer(base + int2(0, 1));
    const float4 c11 = SampleLayer(base + int2(1, 1));
    const float4 warped = lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
    const float4 result = hasSelection != 0 ? lerp(orig, warped, mask) : warped;
    tilePools[TileAtlasPageAtlas(dstPage)][uint3(texel, TileAtlasPageSlice(dstPage))] = result;
}
