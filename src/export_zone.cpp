#include "midori/export_zone.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <ranges>
#include <type_traits>

namespace Midori {

namespace {

constexpr std::uint8_t kExportZoneFlagBackground = 1u << 0;
constexpr std::uint8_t kExportZoneFlagLockAspect = 1u << 1;
constexpr std::uint8_t kExportZoneFlagIncludeBleed = 1u << 2;

constexpr std::uint8_t kExportZoneGuideFlagVisible = 1u << 0;
constexpr std::uint8_t kExportZoneGuideFlagDashed = 1u << 1;

constexpr std::array<std::uint8_t, 4> kExportZonesV2Magic = {'M', 'E', 'Z', '2'};
constexpr std::uint32_t kExportZonesMaxGuides = 64;

// V1 record in CanvasFileMeta::ExportZones, followed by `pathBytes` bytes of UTF-8 path.
struct ExportZoneFileEntryV1 {
    std::int64_t x;
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pathBytes;
    std::uint8_t flags;
    std::array<std::uint8_t, 3> reserved;
};
static_assert(std::is_trivially_copyable_v<ExportZoneFileEntryV1>);
static_assert(sizeof(ExportZoneFileEntryV1) == 32);

struct ExportZoneFileEntryV2 {
    std::int64_t x;
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pathBytes;
    std::uint32_t guideCount;
    float ppi;
    float bleedTop;
    float bleedRight;
    float bleedBottom;
    float bleedLeft;
    std::uint8_t unit;
    std::uint8_t flags;
    std::array<std::uint8_t, 2> reserved;
};
static_assert(std::is_trivially_copyable_v<ExportZoneFileEntryV2>);

struct ExportZoneGuideEntryV2 {
    std::uint32_t nameBytes;
    float top;
    float right;
    float bottom;
    float left;
    float r;
    float g;
    float b;
    float a;
    std::uint8_t flags;
    std::array<std::uint8_t, 3> reserved;
};
static_assert(std::is_trivially_copyable_v<ExportZoneGuideEntryV2>);

[[nodiscard]] double HandleCoord(std::int64_t origin, std::uint32_t size, std::int8_t handle) noexcept {
    const double start = static_cast<double>(origin);
    const double extent = static_cast<double>(size);
    return start + ((static_cast<double>(handle) + 1.0) * 0.5 * extent);
}

[[nodiscard]] double UnitsPerInch(ExportZoneUnit unit) noexcept {
    switch (unit) {
        case ExportZoneUnit::Mm:
            return 25.4;
        case ExportZoneUnit::Cm:
            return 2.54;
        case ExportZoneUnit::In:
            return 1.0;
        case ExportZoneUnit::Px:
            return 0.0;
    }
    return 0.0;
}

[[nodiscard]] ExportZoneInsets InsetsToPx(const ExportZoneInsets& insets, ExportZoneUnit unit, float ppi) noexcept {
    return ExportZoneInsets{
        .top = std::max(0.0f, std::round(static_cast<float>(ExportZoneUnitToPx(insets.top, unit, ppi)))),
        .right = std::max(0.0f, std::round(static_cast<float>(ExportZoneUnitToPx(insets.right, unit, ppi)))),
        .bottom = std::max(0.0f, std::round(static_cast<float>(ExportZoneUnitToPx(insets.bottom, unit, ppi)))),
        .left = std::max(0.0f, std::round(static_cast<float>(ExportZoneUnitToPx(insets.left, unit, ppi)))),
    };
}

[[nodiscard]] ExportZoneInsets InsetsFromPx(const ExportZoneInsets& insets, ExportZoneUnit unit, float ppi) noexcept {
    return ExportZoneInsets{
        .top = std::max(0.0f, static_cast<float>(ExportZonePxToUnit(insets.top, unit, ppi))),
        .right = std::max(0.0f, static_cast<float>(ExportZonePxToUnit(insets.right, unit, ppi))),
        .bottom = std::max(0.0f, static_cast<float>(ExportZonePxToUnit(insets.bottom, unit, ppi))),
        .left = std::max(0.0f, static_cast<float>(ExportZonePxToUnit(insets.left, unit, ppi))),
    };
}

[[nodiscard]] bool DeserializeV1(std::span<const std::byte> data, std::vector<ExportZone>& zones) noexcept {
    std::vector<ExportZone> parsed;
    std::size_t offset = 0;
    std::uint32_t nextId = 1;
    while (offset < data.size()) {
        if (data.size() - offset < sizeof(ExportZoneFileEntryV1)) {
            return false;
        }
        ExportZoneFileEntryV1 entry{};
        std::memcpy(&entry, data.data() + offset, sizeof(entry));
        offset += sizeof(entry);
        if (entry.width == 0 || entry.width > kPlatformImageSideMax || entry.height == 0
            || entry.height > kPlatformImageSideMax) {
            return false;
        }
        if (data.size() - offset < entry.pathBytes) {
            return false;
        }
        std::filesystem::path path;
        if (entry.pathBytes > 0) {
            const auto* chars = reinterpret_cast<const char8_t*>(data.data() + offset);
            path = std::filesystem::path(std::u8string(chars, chars + entry.pathBytes));
            offset += entry.pathBytes;
        }
        parsed.push_back(ExportZone{
            .path = std::move(path),
            .x = entry.x,
            .y = entry.y,
            .width = entry.width,
            .height = entry.height,
            .id = nextId++,
            .background = (entry.flags & kExportZoneFlagBackground) != 0,
            .selected = false,
        });
    }
    zones = std::move(parsed);
    return true;
}

[[nodiscard]] bool DeserializeV2(std::span<const std::byte> data, std::vector<ExportZone>& zones) noexcept {
    if (data.size() < kExportZonesV2Magic.size() + sizeof(std::uint32_t)) {
        return false;
    }
    if (std::memcmp(data.data(), kExportZonesV2Magic.data(), kExportZonesV2Magic.size()) != 0) {
        return false;
    }
    std::size_t offset = kExportZonesV2Magic.size();
    std::uint32_t count = 0;
    std::memcpy(&count, data.data() + offset, sizeof(count));
    offset += sizeof(count);

    std::vector<ExportZone> parsed;
    parsed.reserve(count);
    std::uint32_t nextId = 1;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (data.size() - offset < sizeof(ExportZoneFileEntryV2)) {
            return false;
        }
        ExportZoneFileEntryV2 entry{};
        std::memcpy(&entry, data.data() + offset, sizeof(entry));
        offset += sizeof(entry);
        if (entry.width == 0 || entry.width > kPlatformImageSideMax || entry.height == 0
            || entry.height > kPlatformImageSideMax || entry.guideCount > kExportZonesMaxGuides) {
            return false;
        }
        if (data.size() - offset < entry.pathBytes) {
            return false;
        }
        std::filesystem::path path;
        if (entry.pathBytes > 0) {
            const auto* chars = reinterpret_cast<const char8_t*>(data.data() + offset);
            path = std::filesystem::path(std::u8string(chars, chars + entry.pathBytes));
            offset += entry.pathBytes;
        }

        std::vector<ExportZoneGuide> guides;
        guides.reserve(entry.guideCount);
        for (std::uint32_t g = 0; g < entry.guideCount; ++g) {
            if (data.size() - offset < sizeof(ExportZoneGuideEntryV2)) {
                return false;
            }
            ExportZoneGuideEntryV2 ge{};
            std::memcpy(&ge, data.data() + offset, sizeof(ge));
            offset += sizeof(ge);
            if (data.size() - offset < ge.nameBytes) {
                return false;
            }
            std::string name;
            if (ge.nameBytes > 0) {
                const auto* chars = reinterpret_cast<const char*>(data.data() + offset);
                name.assign(chars, ge.nameBytes);
                offset += ge.nameBytes;
            }
            guides.push_back(ExportZoneGuide{
                .name = std::move(name),
                .insets = ExportZoneInsets{
                    .top = std::max(0.0f, ge.top),
                    .right = std::max(0.0f, ge.right),
                    .bottom = std::max(0.0f, ge.bottom),
                    .left = std::max(0.0f, ge.left),
                },
                .color = Color::Srgb{.r = ge.r, .g = ge.g, .b = ge.b, .a = ge.a},
                .visible = (ge.flags & kExportZoneGuideFlagVisible) != 0,
                .dashed = (ge.flags & kExportZoneGuideFlagDashed) != 0,
            });
        }

        const ExportZoneUnit unit = entry.unit <= static_cast<std::uint8_t>(ExportZoneUnit::In)
                                        ? static_cast<ExportZoneUnit>(entry.unit)
                                        : ExportZoneUnit::Px;
        parsed.push_back(ExportZone{
            .path = std::move(path),
            .x = entry.x,
            .y = entry.y,
            .width = entry.width,
            .height = entry.height,
            .id = nextId++,
            .background = (entry.flags & kExportZoneFlagBackground) != 0,
            .selected = false,
            .unit = unit,
            .ppi = ExportZoneClampPpi(entry.ppi),
            .lockAspectRatio = (entry.flags & kExportZoneFlagLockAspect) != 0,
            .includeBleedInExport = (entry.flags & kExportZoneFlagIncludeBleed) != 0,
            .bleed = ExportZoneInsets{
                .top = std::max(0.0f, entry.bleedTop),
                .right = std::max(0.0f, entry.bleedRight),
                .bottom = std::max(0.0f, entry.bleedBottom),
                .left = std::max(0.0f, entry.bleedLeft),
            },
            .guides = std::move(guides),
        });
    }
    if (offset != data.size()) {
        return false;
    }
    zones = std::move(parsed);
    return true;
}

template <typename T>
void AppendBytes(std::vector<std::byte>& out, const T& value) noexcept {
    const std::size_t pos = out.size();
    out.resize(pos + sizeof(T));
    std::memcpy(out.data() + pos, &value, sizeof(T));
}

void AppendSpan(std::vector<std::byte>& out, std::string_view text) noexcept {
    if (text.empty()) {
        return;
    }
    const std::size_t pos = out.size();
    out.resize(pos + text.size());
    std::memcpy(out.data() + pos, text.data(), text.size());
}

} // namespace

float ExportZoneClampPpi(float ppi) noexcept {
    if (!std::isfinite(ppi) || ppi <= 0.0f) {
        return kExportZonePpiDefault;
    }
    return std::clamp(ppi, kExportZonePpiMin, kExportZonePpiMax);
}

double ExportZoneUnitToPx(double value, ExportZoneUnit unit, float ppi) noexcept {
    if (unit == ExportZoneUnit::Px) {
        return value;
    }
    const double perInch = UnitsPerInch(unit);
    return perInch > 0.0 ? (value * static_cast<double>(ExportZoneClampPpi(ppi)) / perInch) : value;
}

double ExportZonePxToUnit(double px, ExportZoneUnit unit, float ppi) noexcept {
    if (unit == ExportZoneUnit::Px) {
        return px;
    }
    const double perInch = UnitsPerInch(unit);
    return perInch > 0.0 ? (px * perInch / static_cast<double>(ExportZoneClampPpi(ppi))) : px;
}

ExportZoneBounds ExportZoneExportBounds(const ExportZone& zone) noexcept {
    std::int64_t left = zone.x;
    std::int64_t top = zone.y;
    std::int64_t right = zone.x + static_cast<std::int64_t>(zone.width);
    std::int64_t bottom = zone.y + static_cast<std::int64_t>(zone.height);
    if (zone.includeBleedInExport && !zone.bleed.Empty()) {
        left -= static_cast<std::int64_t>(std::llround(std::max(0.0f, zone.bleed.left)));
        top -= static_cast<std::int64_t>(std::llround(std::max(0.0f, zone.bleed.top)));
        right += static_cast<std::int64_t>(std::llround(std::max(0.0f, zone.bleed.right)));
        bottom += static_cast<std::int64_t>(std::llround(std::max(0.0f, zone.bleed.bottom)));
    }
    constexpr auto kMaxSide = static_cast<std::int64_t>(kPlatformImageSideMax);
    const std::int64_t w = std::clamp(right - left, std::int64_t{1}, kMaxSide);
    const std::int64_t h = std::clamp(bottom - top, std::int64_t{1}, kMaxSide);
    return ExportZoneBounds{
        .x = left,
        .y = top,
        .width = static_cast<std::uint32_t>(w),
        .height = static_cast<std::uint32_t>(h),
    };
}

const std::vector<ExportZonePreset>& ExportZoneBuiltInPresets() noexcept {
    static const std::vector<ExportZonePreset> kPresets = {
        // Manga manuscript presets (trim/finish size + outward bleed + inner frame / kihon-waku)
        ExportZonePreset{
            .name = "B4 Commercial Manga (600 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 220.0f,
            .height = 310.0f,
            .ppi = 600.0f,
            .bleed = {.top = 5.0f, .right = 5.0f, .bottom = 5.0f, .left = 5.0f},
            .guides =
                {
                    ExportZoneGuide{
                        .name = "Inner frame (Kihon-waku)",
                        .insets = {.top = 20.0f, .right = 20.0f, .bottom = 20.0f, .left = 20.0f},
                        .color = {.r = 0.25f, .g = 0.72f, .b = 0.95f, .a = 0.85f},
                        .visible = true,
                        .dashed = false,
                    },
                },
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "B5 Manga / Doujinshi (600 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 182.0f,
            .height = 257.0f,
            .ppi = 600.0f,
            .bleed = {.top = 3.0f, .right = 3.0f, .bottom = 3.0f, .left = 3.0f},
            .guides =
                {
                    ExportZoneGuide{
                        .name = "Inner frame (Kihon-waku)",
                        .insets = {.top = 18.5f, .right = 16.0f, .bottom = 18.5f, .left = 16.0f},
                        .color = {.r = 0.25f, .g = 0.72f, .b = 0.95f, .a = 0.85f},
                        .visible = true,
                        .dashed = false,
                    },
                },
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "B5 Manga / Doujinshi (350 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 182.0f,
            .height = 257.0f,
            .ppi = 350.0f,
            .bleed = {.top = 3.0f, .right = 3.0f, .bottom = 3.0f, .left = 3.0f},
            .guides =
                {
                    ExportZoneGuide{
                        .name = "Inner frame (Kihon-waku)",
                        .insets = {.top = 18.5f, .right = 16.0f, .bottom = 18.5f, .left = 16.0f},
                        .color = {.r = 0.25f, .g = 0.72f, .b = 0.95f, .a = 0.85f},
                        .visible = true,
                        .dashed = false,
                    },
                },
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "A5 Doujinshi (350 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 148.0f,
            .height = 210.0f,
            .ppi = 350.0f,
            .bleed = {.top = 3.0f, .right = 3.0f, .bottom = 3.0f, .left = 3.0f},
            .guides =
                {
                    ExportZoneGuide{
                        .name = "Inner frame (Kihon-waku)",
                        .insets = {.top = 15.0f, .right = 14.0f, .bottom = 15.0f, .left = 14.0f},
                        .color = {.r = 0.25f, .g = 0.72f, .b = 0.95f, .a = 0.85f},
                        .visible = true,
                        .dashed = false,
                    },
                },
            .builtIn = true,
        },
        // Standard ISO print presets
        ExportZonePreset{
            .name = "A4 (96 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 210.0f,
            .height = 297.0f,
            .ppi = 96.0f,
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "A4 (300 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 210.0f,
            .height = 297.0f,
            .ppi = 300.0f,
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "A4 (600 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 210.0f,
            .height = 297.0f,
            .ppi = 600.0f,
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "A5 (300 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 148.0f,
            .height = 210.0f,
            .ppi = 300.0f,
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "B5 (300 PPI)",
            .unit = ExportZoneUnit::Mm,
            .width = 182.0f,
            .height = 257.0f,
            .ppi = 300.0f,
            .builtIn = true,
        },
        // Digital / Screen presets
        ExportZonePreset{
            .name = "Full HD (1920x1080)",
            .unit = ExportZoneUnit::Px,
            .width = 1920.0f,
            .height = 1080.0f,
            .ppi = 96.0f,
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "4K UHD (3840x2160)",
            .unit = ExportZoneUnit::Px,
            .width = 3840.0f,
            .height = 2160.0f,
            .ppi = 96.0f,
            .builtIn = true,
        },
        ExportZonePreset{
            .name = "Webtoon (800x1280)",
            .unit = ExportZoneUnit::Px,
            .width = 800.0f,
            .height = 1280.0f,
            .ppi = 96.0f,
            .builtIn = true,
        },
    };
    return kPresets;
}

void ExportZoneApplyPreset(ExportZone& zone, const ExportZonePreset& preset) noexcept {
    zone.unit = preset.unit;
    zone.ppi = ExportZoneClampPpi(preset.ppi);
    const double pxW = ExportZoneUnitToPx(preset.width, preset.unit, zone.ppi);
    const double pxH = ExportZoneUnitToPx(preset.height, preset.unit, zone.ppi);
    zone.width = static_cast<std::uint32_t>(
        std::clamp(static_cast<std::int64_t>(std::llround(pxW)), std::int64_t{1},
                   static_cast<std::int64_t>(kPlatformImageSideMax)));
    zone.height = static_cast<std::uint32_t>(
        std::clamp(static_cast<std::int64_t>(std::llround(pxH)), std::int64_t{1},
                   static_cast<std::int64_t>(kPlatformImageSideMax)));
    zone.bleed = InsetsToPx(preset.bleed, preset.unit, zone.ppi);
    zone.guides.clear();
    zone.guides.reserve(preset.guides.size());
    for (const ExportZoneGuide& g : preset.guides) {
        zone.guides.push_back(ExportZoneGuide{
            .name = g.name,
            .insets = InsetsToPx(g.insets, preset.unit, zone.ppi),
            .color = g.color,
            .visible = g.visible,
            .dashed = g.dashed,
        });
    }
}

ExportZonePreset ExportZonePresetFromZone(const ExportZone& zone, std::string name) noexcept {
    ExportZonePreset preset{
        .name = std::move(name),
        .unit = zone.unit,
        .width = static_cast<float>(ExportZonePxToUnit(zone.width, zone.unit, zone.ppi)),
        .height = static_cast<float>(ExportZonePxToUnit(zone.height, zone.unit, zone.ppi)),
        .ppi = ExportZoneClampPpi(zone.ppi),
        .bleed = InsetsFromPx(zone.bleed, zone.unit, zone.ppi),
        .guides = {},
        .builtIn = false,
    };
    preset.guides.reserve(zone.guides.size());
    for (const ExportZoneGuide& g : zone.guides) {
        preset.guides.push_back(ExportZoneGuide{
            .name = g.name,
            .insets = InsetsFromPx(g.insets, zone.unit, zone.ppi),
            .color = g.color,
            .visible = g.visible,
            .dashed = g.dashed,
        });
    }
    return preset;
}

std::vector<std::byte> ExportZonesSerialize(std::span<const ExportZone> zones) noexcept {
    std::vector<std::byte> out;
    AppendBytes(out, kExportZonesV2Magic);
    const auto count = static_cast<std::uint32_t>(zones.size());
    AppendBytes(out, count);
    for (const ExportZone& zone : zones) {
        const std::string utf8 = PathUtf8(zone.path);
        const std::size_t guideCount = std::min<std::size_t>(zone.guides.size(), kExportZonesMaxGuides);
        std::uint8_t flags = 0;
        if (zone.background) {
            flags |= kExportZoneFlagBackground;
        }
        if (zone.lockAspectRatio) {
            flags |= kExportZoneFlagLockAspect;
        }
        if (zone.includeBleedInExport) {
            flags |= kExportZoneFlagIncludeBleed;
        }
        const ExportZoneFileEntryV2 entry{
            .x = zone.x,
            .y = zone.y,
            .width = std::clamp(zone.width, std::uint32_t{1}, kPlatformImageSideMax),
            .height = std::clamp(zone.height, std::uint32_t{1}, kPlatformImageSideMax),
            .pathBytes = static_cast<std::uint32_t>(utf8.size()),
            .guideCount = static_cast<std::uint32_t>(guideCount),
            .ppi = ExportZoneClampPpi(zone.ppi),
            .bleedTop = std::max(0.0f, zone.bleed.top),
            .bleedRight = std::max(0.0f, zone.bleed.right),
            .bleedBottom = std::max(0.0f, zone.bleed.bottom),
            .bleedLeft = std::max(0.0f, zone.bleed.left),
            .unit = static_cast<std::uint8_t>(zone.unit),
            .flags = flags,
            .reserved = {},
        };
        AppendBytes(out, entry);
        AppendSpan(out, utf8);
        for (std::size_t g = 0; g < guideCount; ++g) {
            const ExportZoneGuide& guide = zone.guides[g];
            std::uint8_t gflags = 0;
            if (guide.visible) {
                gflags |= kExportZoneGuideFlagVisible;
            }
            if (guide.dashed) {
                gflags |= kExportZoneGuideFlagDashed;
            }
            const ExportZoneGuideEntryV2 ge{
                .nameBytes = static_cast<std::uint32_t>(guide.name.size()),
                .top = std::max(0.0f, guide.insets.top),
                .right = std::max(0.0f, guide.insets.right),
                .bottom = std::max(0.0f, guide.insets.bottom),
                .left = std::max(0.0f, guide.insets.left),
                .r = guide.color.r,
                .g = guide.color.g,
                .b = guide.color.b,
                .a = guide.color.a,
                .flags = gflags,
                .reserved = {},
            };
            AppendBytes(out, ge);
            AppendSpan(out, guide.name);
        }
    }
    return out;
}

bool ExportZonesDeserialize(std::span<const std::byte> data, std::vector<ExportZone>& zones) noexcept {
    if (data.empty()) {
        zones.clear();
        return true;
    }
    if (data.size() >= kExportZonesV2Magic.size()
        && std::memcmp(data.data(), kExportZonesV2Magic.data(), kExportZonesV2Magic.size()) == 0) {
        if (DeserializeV2(data, zones)) {
            return true;
        }
    }
    return DeserializeV1(data, zones);
}

std::filesystem::path ExportZoneResolvePath(const std::filesystem::path& zonePath,
                                            const std::filesystem::path& canvasPath) noexcept {
    if (zonePath.empty() || zonePath.is_absolute() || canvasPath.empty()) {
        return zonePath;
    }
    return canvasPath.parent_path() / zonePath;
}

std::string ExportZoneFileName(const ExportZone& zone) noexcept {
    if (zone.path.empty()) {
        return {};
    }
    const std::filesystem::path name = zone.path.filename();
    return PathUtf8(name.empty() ? zone.path : name);
}

ExportZone* ExportZoneFind(std::vector<ExportZone>& zones, std::uint32_t id) noexcept {
    const auto found = std::ranges::find(zones, id, &ExportZone::id);
    return found == zones.end() ? nullptr : &*found;
}

const ExportZone* ExportZoneFind(std::span<const ExportZone> zones, std::uint32_t id) noexcept {
    const auto found = std::ranges::find(zones, id, &ExportZone::id);
    return found == zones.end() ? nullptr : &*found;
}

ExportZoneHit ExportZoneHitTest(std::span<const ExportZone> zones, double x, double y, double reach) noexcept {
    // Handles of selected zones first, front to back.
    for (std::size_t i = zones.size(); i > 0; --i) {
        const ExportZone& zone = zones[i - 1];
        if (!zone.selected) {
            continue;
        }
        for (std::int8_t hy = -1; hy <= 1; ++hy) {
            for (std::int8_t hx = -1; hx <= 1; ++hx) {
                if (hx == 0 && hy == 0) {
                    continue;
                }
                const double px = HandleCoord(zone.x, zone.width, hx);
                const double py = HandleCoord(zone.y, zone.height, hy);
                if (std::hypot(x - px, y - py) <= reach) {
                    return ExportZoneHit{
                        .id = zone.id, .mode = ExportZoneDragMode::Resize, .handleX = hx, .handleY = hy};
                }
            }
        }
    }
    // Interiors: selected zones first, then unselected, front to back.
    for (const bool wantSelected : {true, false}) {
        for (std::size_t i = zones.size(); i > 0; --i) {
            const ExportZone& zone = zones[i - 1];
            if (zone.selected != wantSelected) {
                continue;
            }
            const double left = static_cast<double>(zone.x);
            const double top = static_cast<double>(zone.y);
            const double right = left + static_cast<double>(zone.width);
            const double bottom = top + static_cast<double>(zone.height);
            if (x >= left && x <= right && y >= top && y <= bottom) {
                return ExportZoneHit{.id = zone.id, .mode = ExportZoneDragMode::Move, .handleX = 0, .handleY = 0};
            }
        }
    }
    return {};
}

ExportZone ExportZoneResize(const ExportZone& start, std::int8_t handleX, std::int8_t handleY, double pointX,
                            double pointY, bool keepRatio) noexcept {
    ExportZone out = start;
    std::int64_t left = start.x;
    std::int64_t top = start.y;
    std::int64_t right = start.x + static_cast<std::int64_t>(start.width);
    std::int64_t bottom = start.y + static_cast<std::int64_t>(start.height);
    constexpr auto kMaxSide = static_cast<std::int64_t>(kPlatformImageSideMax);
    const bool lockRatio = keepRatio || start.lockAspectRatio;

    if (lockRatio && handleX != 0 && handleY != 0) {
        const double rawW =
            handleX > 0 ? pointX - static_cast<double>(left) : static_cast<double>(right) - pointX;
        const double rawH =
            handleY > 0 ? pointY - static_cast<double>(top) : static_cast<double>(bottom) - pointY;
        const double origW = static_cast<double>(start.width);
        const double origH = static_cast<double>(start.height);
        const double scaleMax = std::min(static_cast<double>(kPlatformImageSideMax) / origW,
                                         static_cast<double>(kPlatformImageSideMax) / origH);
        const double scaleMin = std::max(1.0 / origW, 1.0 / origH);
        const double scale = std::clamp(std::max(rawW / origW, rawH / origH), scaleMin, scaleMax);
        const auto newW = std::clamp(static_cast<std::int64_t>(std::llround(origW * scale)), std::int64_t{1}, kMaxSide);
        const auto newH = std::clamp(static_cast<std::int64_t>(std::llround(origH * scale)), std::int64_t{1}, kMaxSide);
        if (handleX > 0) {
            right = left + newW;
        } else {
            left = right - newW;
        }
        if (handleY > 0) {
            bottom = top + newH;
        } else {
            top = bottom - newH;
        }
    } else if (lockRatio && (handleX != 0 || handleY != 0)) {
        const double origW = static_cast<double>(start.width);
        const double origH = static_cast<double>(start.height);
        const double scaleMax = std::min(static_cast<double>(kPlatformImageSideMax) / origW,
                                         static_cast<double>(kPlatformImageSideMax) / origH);
        const double scaleMin = std::max(1.0 / origW, 1.0 / origH);
        double rawScale = 1.0;
        if (handleX != 0) {
            const double rawW =
                handleX > 0 ? pointX - static_cast<double>(left) : static_cast<double>(right) - pointX;
            rawScale = rawW / origW;
        } else {
            const double rawH =
                handleY > 0 ? pointY - static_cast<double>(top) : static_cast<double>(bottom) - pointY;
            rawScale = rawH / origH;
        }
        const double scale = std::clamp(rawScale, scaleMin, scaleMax);
        const auto newW = std::clamp(static_cast<std::int64_t>(std::llround(origW * scale)), std::int64_t{1}, kMaxSide);
        const auto newH = std::clamp(static_cast<std::int64_t>(std::llround(origH * scale)), std::int64_t{1}, kMaxSide);
        if (handleX > 0) {
            right = left + newW;
            bottom = top + newH;
        } else if (handleX < 0) {
            left = right - newW;
            bottom = top + newH;
        } else if (handleY > 0) {
            bottom = top + newH;
            right = left + newW;
        } else {
            top = bottom - newH;
            right = left + newW;
        }
    } else {
        if (handleX > 0) {
            right = std::clamp(static_cast<std::int64_t>(std::llround(pointX)), left + 1, left + kMaxSide);
        } else if (handleX < 0) {
            left = std::clamp(static_cast<std::int64_t>(std::llround(pointX)), right - kMaxSide, right - 1);
        }
        if (handleY > 0) {
            bottom = std::clamp(static_cast<std::int64_t>(std::llround(pointY)), top + 1, top + kMaxSide);
        } else if (handleY < 0) {
            top = std::clamp(static_cast<std::int64_t>(std::llround(pointY)), bottom - kMaxSide, bottom - 1);
        }
    }
    out.x = left;
    out.y = top;
    out.width = static_cast<std::uint32_t>(right - left);
    out.height = static_cast<std::uint32_t>(bottom - top);
    return out;
}

bool ExportZoneFromPoints(double ax, double ay, double bx, double by, std::int64_t& x, std::int64_t& y,
                          std::uint32_t& width, std::uint32_t& height) noexcept {
    const auto x0 = static_cast<std::int64_t>(std::llround(std::min(ax, bx)));
    const auto x1 = static_cast<std::int64_t>(std::llround(std::max(ax, bx)));
    const auto y0 = static_cast<std::int64_t>(std::llround(std::min(ay, by)));
    const auto y1 = static_cast<std::int64_t>(std::llround(std::max(ay, by)));
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    constexpr auto kMaxSide = static_cast<std::int64_t>(kPlatformImageSideMax);
    const std::int64_t clampedW = std::min(x1 - x0, kMaxSide);
    const std::int64_t clampedH = std::min(y1 - y0, kMaxSide);
    x = bx < ax ? x1 - clampedW : x0;
    y = by < ay ? y1 - clampedH : y0;
    width = static_cast<std::uint32_t>(clampedW);
    height = static_cast<std::uint32_t>(clampedH);
    return true;
}

} // namespace Midori
