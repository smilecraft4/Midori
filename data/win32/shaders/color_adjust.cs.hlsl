#include "atlas.hlsli"

// One UAV per atlas, volatile like the tile pipeline's SRVs; b1 holds the baked 64-sample level curve.
#define COLOR_ADJUST_ROOT_SIGNATURE                                                                    \
    "RootConstants(num32BitConstants = 11, b0),"                                                       \
    "DescriptorTable(UAV(u0, numDescriptors = 256, flags = DESCRIPTORS_VOLATILE)),"                    \
    "CBV(b1),"                                                                                         \
    "DescriptorTable(UAV(u0, space = 1, numDescriptors = 32, flags = DESCRIPTORS_VOLATILE))"

static const uint kColorAdjustGroupSize = 8;
static const uint kColorAdjustMaskEmpty = 0xFFFFFFFE;
static const uint kColorAdjustModeTweak = 0;
static const uint kColorAdjustModeLevels = 1;
static const uint kLevelCurveSamples = 64; // kCurveSamples in curve.hpp

// Pure 32-bit scalars so HLSL and C++ layouts match 1:1 with no vector alignment gaps.
// Mirrors ColorAdjustConstants in win32_graphics.cpp.
cbuffer ColorAdjust : register(b0) {
    uint dstPage;
    uint srcPage;
    uint maskPage;
    uint rectOriginX;
    uint rectOriginY;
    uint mode;
    uint channelMask; // bit 0=R, 1=G, 2=B, 3=A
    float hue;        // degrees [-180, 180]
    float saturation; // [-1, 1]
    float lightness;  // [-1, 1]
    float contrast;   // [-1, 1]
};

// Mirrors StrokeBrushConstants in win32_graphics.cpp; uses the first 64 floats of `curves`.
cbuffer LevelCurve : register(b1) {
    int2 strokeOrigin;
    uint brushTextures;
    uint brushPad;
    float4 levelCurve[16];
};

RWTexture2DArray<float4> tilePools[kTileAtlasMax] : register(u0);
RWTexture2DArray<float> selectionPools[kSelectionAtlasMax] : register(u0, space1);

float4 Load(uint page, uint2 texel) {
    return tilePools[TileAtlasPageAtlas(page)][uint3(texel, TileAtlasPageSlice(page))];
}

float LevelCurveSample(float x) {
    const float t = saturate(x) * (kLevelCurveSamples - 1);
    const uint i = min((uint)t, kLevelCurveSamples - 2);
    const float a = levelCurve[i >> 2][i & 3];
    const float b = levelCurve[(i + 1) >> 2][(i + 1) & 3];
    return saturate(lerp(a, b, t - i));
}

float3 RgbToHsv(float3 c) {
    const float maxC = max(c.r, max(c.g, c.b));
    const float minC = min(c.r, min(c.g, c.b));
    const float delta = maxC - minC;
    float h = 0.0;
    if (delta > 1e-6) {
        if (maxC == c.r) {
            h = fmod((c.g - c.b) / delta, 6.0);
        } else if (maxC == c.g) {
            h = ((c.b - c.r) / delta) + 2.0;
        } else {
            h = ((c.r - c.g) / delta) + 4.0;
        }
        h /= 6.0;
        if (h < 0.0) {
            h += 1.0;
        }
    }
    const float s = maxC > 1e-6 ? delta / maxC : 0.0;
    return float3(h, s, maxC);
}

float3 HsvToRgb(float3 hsv) {
    const float h = frac(hsv.x) * 6.0;
    const float s = saturate(hsv.y);
    const float v = hsv.z;
    const float c = v * s;
    const float x = c * (1.0 - abs(fmod(h, 2.0) - 1.0));
    const float m = v - c;
    float3 rgb = float3(0.0, 0.0, 0.0);
    if (h < 1.0) {
        rgb = float3(c, x, 0.0);
    } else if (h < 2.0) {
        rgb = float3(x, c, 0.0);
    } else if (h < 3.0) {
        rgb = float3(0.0, c, x);
    } else if (h < 4.0) {
        rgb = float3(0.0, x, c);
    } else if (h < 5.0) {
        rgb = float3(x, 0.0, c);
    } else {
        rgb = float3(c, 0.0, x);
    }
    return rgb + m;
}

[RootSignature(COLOR_ADJUST_ROOT_SIGNATURE)]
[numthreads(kColorAdjustGroupSize, kColorAdjustGroupSize, 1)]
void CSMain(uint2 id : SV_DispatchThreadID) {
    const uint2 texel = uint2(rectOriginX, rectOriginY) + id;
    if (any(texel >= kTileTexels)) {
        return;
    }
    const float4 before = Load(srcPage, texel);
    float4 result = before;
    if (maskPage != kColorAdjustMaskEmpty) {
        const float mask = selectionPools[SelectionPageAtlas(maskPage)][uint3(texel, SelectionPageSlice(maskPage))];
        if (mask > 0.0) {
            if (mode == kColorAdjustModeTweak) {
                if (before.a > 1e-5) {
                    float3 rgb = saturate(before.rgb / before.a);
                    float3 hsv = RgbToHsv(rgb);
                    hsv.x = frac(hsv.x + (hue / 360.0));
                    hsv.y = saturate(hsv.y * (1.0 + saturation));
                    rgb = HsvToRgb(hsv);
                    if (lightness > 0.0) {
                        rgb = lerp(rgb, float3(1.0, 1.0, 1.0), lightness);
                    } else if (lightness < 0.0) {
                        rgb *= (1.0 + lightness);
                    }
                    const float factor = contrast >= 0.0 ? 1.0 / max(1.0 - (contrast * 0.95), 0.05) : 1.0 + contrast;
                    rgb = saturate(((rgb - 0.5) * factor) + 0.5);
                    const float4 adjusted = float4(rgb * before.a, before.a);
                    result = lerp(before, adjusted, mask);
                }
            } else {
                const bool hasColor = before.a > 1e-5;
                float3 rgb = hasColor ? saturate(before.rgb / before.a) : float3(0.0, 0.0, 0.0);
                float a = before.a;
                if (hasColor && (channelMask & 1u) != 0) {
                    rgb.r = LevelCurveSample(rgb.r);
                }
                if (hasColor && (channelMask & 2u) != 0) {
                    rgb.g = LevelCurveSample(rgb.g);
                }
                if (hasColor && (channelMask & 4u) != 0) {
                    rgb.b = LevelCurveSample(rgb.b);
                }
                if ((channelMask & 8u) != 0) {
                    a = LevelCurveSample(a);
                }
                const float4 adjusted = float4(rgb * a, a);
                result = lerp(before, adjusted, mask);
            }
        }
    }
    tilePools[TileAtlasPageAtlas(dstPage)][uint3(texel, TileAtlasPageSlice(dstPage))] = result;
}
