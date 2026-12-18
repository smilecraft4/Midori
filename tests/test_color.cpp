#include "test.hpp"

#include "midori/color.hpp"
#include "midori/stroke.hpp"

#include <array>

namespace Midori {

void TestColor(TestContext& t) noexcept {
    constexpr std::array kColors = {
        Color::Srgb{.r = 0.0f, .g = 0.0f, .b = 0.0f, .a = 1.0f},
        Color::Srgb{.r = 1.0f, .g = 1.0f, .b = 1.0f, .a = 1.0f},
        Color::Srgb{.r = 0.2f, .g = 0.5f, .b = 0.9f, .a = 0.25f},
        Color::Srgb{.r = 1.0f, .g = 0.0f, .b = 0.0f, .a = 0.0f},
    };
    // Each space and back, alpha untouched.
    for (const Color::Srgb color : kColors) {
        const Color::Srgb linear = Color::ToSrgb(Color::ToLinear(color));
        MIDORI_CHECK_NEAR(t, linear.r, color.r, 1e-5);
        MIDORI_CHECK_NEAR(t, linear.g, color.g, 1e-5);
        MIDORI_CHECK_NEAR(t, linear.b, color.b, 1e-5);
        MIDORI_CHECK(t, linear.a == color.a);
        const Color::Srgb okLab = Color::ToSrgb(Color::ToOkLab(color));
        MIDORI_CHECK_NEAR(t, okLab.r, color.r, 2e-4);
        MIDORI_CHECK_NEAR(t, okLab.g, color.g, 2e-4);
        MIDORI_CHECK_NEAR(t, okLab.b, color.b, 2e-4);
        MIDORI_CHECK(t, okLab.a == color.a);
    }

    // sRGB's 0.5 is about 21% of the light; OkLab's white is L 1 with no hue, its black L 0.
    MIDORI_CHECK_NEAR(t, Color::ToLinear(Color::Srgb{.r = 0.5f, .g = 0.5f, .b = 0.5f, .a = 1.0f}).r, 0.21404, 1e-4);
    const Color::OkLab white = Color::ToOkLab(kColors[1]);
    MIDORI_CHECK_NEAR(t, white.L, 1.0f, 1e-3);
    MIDORI_CHECK_NEAR(t, white.a, 0.0f, 1e-3);
    MIDORI_CHECK_NEAR(t, white.b, 0.0f, 1e-3);
    MIDORI_CHECK_NEAR(t, Color::ToOkLab(kColors[0]).L, 0.0f, 1e-6);

    // ColorAdjustApply: identity preserves RGB and alpha.
    const Color::Srgb sample{.r = 0.8f, .g = 0.2f, .b = 0.4f, .a = 0.75f};
    const Color::Srgb id = ColorAdjustApply(sample, ColorAdjustParams{});
    MIDORI_CHECK_NEAR(t, id.r, sample.r, 1e-5);
    MIDORI_CHECK_NEAR(t, id.g, sample.g, 1e-5);
    MIDORI_CHECK_NEAR(t, id.b, sample.b, 1e-5);
    MIDORI_CHECK(t, id.a == sample.a);

    // Hue shift +120 degrees maps pure red -> pure green.
    const Color::Srgb red{.r = 1.0f, .g = 0.0f, .b = 0.0f, .a = 1.0f};
    const Color::Srgb shifted = ColorAdjustApply(red, ColorAdjustParams{.hue = 120.0f});
    MIDORI_CHECK_NEAR(t, shifted.r, 0.0f, 1e-5);
    MIDORI_CHECK_NEAR(t, shifted.g, 1.0f, 1e-5);
    MIDORI_CHECK_NEAR(t, shifted.b, 0.0f, 1e-5);

    // Saturation -1.0 desaturates to max channel value (HSV V).
    const Color::Srgb desat = ColorAdjustApply(sample, ColorAdjustParams{.saturation = -1.0f});
    MIDORI_CHECK_NEAR(t, desat.r, 0.8f, 1e-5);
    MIDORI_CHECK_NEAR(t, desat.g, 0.8f, 1e-5);
    MIDORI_CHECK_NEAR(t, desat.b, 0.8f, 1e-5);

    // Lightness +1.0 -> white, -1.0 -> black.
    const Color::Srgb lighter = ColorAdjustApply(sample, ColorAdjustParams{.lightness = 1.0f});
    MIDORI_CHECK_NEAR(t, lighter.r, 1.0f, 1e-5);
    MIDORI_CHECK_NEAR(t, lighter.g, 1.0f, 1e-5);
    MIDORI_CHECK_NEAR(t, lighter.b, 1.0f, 1e-5);
    const Color::Srgb darker = ColorAdjustApply(sample, ColorAdjustParams{.lightness = -1.0f});
    MIDORI_CHECK_NEAR(t, darker.r, 0.0f, 1e-5);
    MIDORI_CHECK_NEAR(t, darker.g, 0.0f, 1e-5);
    MIDORI_CHECK_NEAR(t, darker.b, 0.0f, 1e-5);

    // Contrast -1.0 collapses toward mid-gray 0.5.
    const Color::Srgb flat = ColorAdjustApply(sample, ColorAdjustParams{.contrast = -1.0f});
    MIDORI_CHECK_NEAR(t, flat.r, 0.5f, 1e-5);
    MIDORI_CHECK_NEAR(t, flat.g, 0.5f, 1e-5);
    MIDORI_CHECK_NEAR(t, flat.b, 0.5f, 1e-5);

    // Levels with Bezier curve: lift midtones (0.5 -> 0.8), default channels RGB only (alpha untouched).
    Curve lifted{};
    lifted.count = 3;
    lifted.points[0] = {.x = 0.0f, .y = 0.0f};
    lifted.points[1] = {.x = 0.5f, .y = 0.8f};
    lifted.points[2] = {.x = 1.0f, .y = 1.0f};
    const Color::Srgb mid{.r = 0.5f, .g = 0.5f, .b = 0.5f, .a = 0.5f};
    const Color::Srgb rgbOnly =
        ColorAdjustApply(mid, ColorAdjustParams{.curve = lifted, .mode = ColorAdjustMode::Levels});
    MIDORI_CHECK_NEAR(t, rgbOnly.r, 0.8f, 1e-3);
    MIDORI_CHECK_NEAR(t, rgbOnly.g, 0.8f, 1e-3);
    MIDORI_CHECK_NEAR(t, rgbOnly.b, 0.8f, 1e-3);
    MIDORI_CHECK_NEAR(t, rgbOnly.a, 0.5f, 1e-5); // alpha off by default

    // Single channel R + A enabled: only R and A follow the curve, G and B stay untouched.
    const Color::Srgb raOnly = ColorAdjustApply(
        mid, ColorAdjustParams{.curve = lifted,
                               .mode = ColorAdjustMode::Levels,
                               .channels = static_cast<std::uint8_t>(kColorChannelR | kColorChannelA)});
    MIDORI_CHECK_NEAR(t, raOnly.r, 0.8f, 1e-3);
    MIDORI_CHECK_NEAR(t, raOnly.g, 0.5f, 1e-5);
    MIDORI_CHECK_NEAR(t, raOnly.b, 0.5f, 1e-5);
    MIDORI_CHECK_NEAR(t, raOnly.a, 0.8f, 1e-3);
}

} // namespace Midori
