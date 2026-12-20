#include "midori/ruler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <ranges>
#include <type_traits>
#include <utility>

namespace Midori {

namespace {

constexpr std::uint8_t kRulerFlagEnabled = 1u << 0;
constexpr double kRulerEpsilon = 1e-9;

// Header preceding each ruler's kind-specific payload in CanvasFileMeta::Rulers.
struct RulerFileHeader {
    std::uint8_t kind;
    std::uint8_t flags;
    std::array<std::uint8_t, 2> reserved;
    std::uint32_t payloadBytes;
};
static_assert(std::is_trivially_copyable_v<RulerFileHeader>);
static_assert(sizeof(RulerFileHeader) == 8);

struct LineRulerFilePayload {
    double ax;
    double ay;
    double bx;
    double by;
};
static_assert(std::is_trivially_copyable_v<LineRulerFilePayload>);
static_assert(sizeof(LineRulerFilePayload) == 32);

struct LineRulerFilePayloadV2 {
    double ax;
    double ay;
    double bx;
    double by;
    RulerColor color;
};
static_assert(std::is_trivially_copyable_v<LineRulerFilePayloadV2>);
static_assert(sizeof(LineRulerFilePayloadV2) == 40);

struct RadialSymmetryFilePayload {
    double cx;
    double cy;
    double angle;
    std::uint32_t count;
    std::uint32_t reserved;
};
static_assert(std::is_trivially_copyable_v<RadialSymmetryFilePayload>);
static_assert(sizeof(RadialSymmetryFilePayload) == 32);

struct RadialSymmetryFilePayloadV2 {
    double cx;
    double cy;
    double angle;
    std::uint32_t count;
    RulerColor color;
};
static_assert(std::is_trivially_copyable_v<RadialSymmetryFilePayloadV2>);
static_assert(sizeof(RadialSymmetryFilePayloadV2) == 32);

struct PerspectiveAxisFilePayload {
    double vpX;
    double vpY;
    double dirX;
    double dirY;
    LineRulerFilePayload guideA;
    LineRulerFilePayload guideB;
    std::uint8_t finite;
    std::uint8_t enabled;
    RulerColor color;
    std::array<std::uint8_t, 2> reserved;
};
static_assert(std::is_trivially_copyable_v<PerspectiveAxisFilePayload>);
static_assert(sizeof(PerspectiveAxisFilePayload) == 104);

struct PerspectiveRulerFilePayload {
    double centerX;
    double centerY;
    double refSize;
    double fovDegrees;
    double horizonOffset;
    double pitchDegrees;
    double rollDegrees;
    double yawDegrees;
    std::uint8_t mode;
    std::uint8_t selectedAxis;
    std::array<std::uint8_t, 6> reserved;
    std::array<PerspectiveAxisFilePayload, kPerspectiveAxesMax> axes;
};
static_assert(std::is_trivially_copyable_v<PerspectiveRulerFilePayload>);
static_assert(sizeof(PerspectiveRulerFilePayload) == 72 + (3 * 104));

struct PerspectiveRulerFilePayloadV2 {
    PerspectiveRulerFilePayload v1;
    double fisheye;
};
static_assert(std::is_trivially_copyable_v<PerspectiveRulerFilePayloadV2>);
static_assert(sizeof(PerspectiveRulerFilePayloadV2) == sizeof(PerspectiveRulerFilePayload) + 8);

[[nodiscard]] bool PerspectiveAxisValid(const PerspectiveAxis& axis) noexcept {
    if (!std::isfinite(axis.vpX) || !std::isfinite(axis.vpY) || !std::isfinite(axis.dirX)
        || !std::isfinite(axis.dirY)) {
        return false;
    }
    if (!axis.finite) {
        const double lenSq = (axis.dirX * axis.dirX) + (axis.dirY * axis.dirY);
        if (lenSq <= kRulerEpsilon * kRulerEpsilon) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool PerspectiveValid(const PerspectiveRuler& rig) noexcept {
    if (!std::isfinite(rig.centerX) || !std::isfinite(rig.centerY) || !std::isfinite(rig.refSize)
        || rig.refSize <= kRulerEpsilon || !std::isfinite(rig.fovDegrees) || !std::isfinite(rig.horizonOffset)
        || !std::isfinite(rig.pitchDegrees) || !std::isfinite(rig.rollDegrees) || !std::isfinite(rig.yawDegrees)
        || !std::isfinite(rig.fisheye)) {
        return false;
    }
    if (std::to_underlying(rig.mode) >= std::to_underlying(PerspectiveMode::Count_)) {
        return false;
    }
    if (rig.selectedAxis > kPerspectiveAxesMax) {
        return false;
    }
    for (const PerspectiveAxis& axis : rig.axes) {
        if (!PerspectiveAxisValid(axis)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] double PerspectiveFocalLength(const PerspectiveRuler& rig) noexcept {
    const double fovRad =
        std::clamp(rig.fovDegrees, kPerspectiveFovMin, kPerspectiveFovMax) * (std::numbers::pi / 180.0);
    const double halfTan = std::tan(fovRad * 0.5);
    return (std::max(rig.refSize, 1.0) * 0.5) / std::max(halfTan, 1e-4);
}

struct PerspVec3 {
    double x;
    double y;
    double z;
};

struct PerspCamera {
    double centerX{};
    double centerY{};
    double principalU{};
    double principalV{};
    double f{500.0};
    double cosR{1.0};
    double sinR{};
    double k{}; // fisheye curvature in [0, 1]
    std::array<PerspVec3, kPerspectiveAxesMax> axes{};
};

[[nodiscard]] PerspCamera PerspCameraFromRig(const PerspectiveRuler& rig) noexcept {
    const double f = PerspectiveFocalLength(rig);
    const double rollRad = rig.rollDegrees * (std::numbers::pi / 180.0);
    double principalU = 0.0;
    double principalV = 0.0;
    double pitchRad = 0.0;
    double yawRad = 0.0;
    if (rig.mode == PerspectiveMode::OnePoint) {
        principalV = rig.horizonOffset * rig.refSize;
        principalU = std::tan(std::clamp(rig.yawDegrees * (std::numbers::pi / 180.0), -1.2, 1.2)) * f * 0.5;
    } else if (rig.mode == PerspectiveMode::TwoPoint) {
        principalV = rig.horizonOffset * rig.refSize;
        yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
    } else {
        pitchRad = rig.pitchDegrees * (std::numbers::pi / 180.0);
        yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
    }
    const double cY = std::cos(yawRad);
    const double sY = std::sin(yawRad);
    const double cP = std::cos(pitchRad);
    const double sP = std::sin(pitchRad);

    PerspCamera cam{
        .centerX = rig.centerX,
        .centerY = rig.centerY,
        .principalU = principalU,
        .principalV = principalV,
        .f = f,
        .cosR = std::cos(rollRad),
        .sinR = std::sin(rollRad),
        .k = std::clamp(rig.fisheye, kPerspectiveFisheyeMin, kPerspectiveFisheyeMax),
        .axes = {},
    };
    if (rig.mode == PerspectiveMode::OnePoint) {
        cam.axes[0] = {1.0, 0.0, 0.0};
        cam.axes[1] = {0.0, 1.0, 0.0};
        cam.axes[2] = {0.0, 0.0, 1.0};
    } else {
        cam.axes[0] = {-cY, -sY * sP, sY * cP};
        cam.axes[1] = {0.0, cP, sP};
        cam.axes[2] = {sY, -cY * sP, cY * cP};
    }
    return cam;
}

// Generalized stereographic projection: k = 0 -> rectilinear pinhole, k = 1 -> full 5-point stereographic fisheye.
[[nodiscard]] bool PerspProjectDir(const PerspCamera& cam, PerspVec3 d, double& outX, double& outY) noexcept {
    const double denom = d.z + cam.k;
    if (denom <= 0.04) {
        return false;
    }
    const double s = (cam.f * (1.0 + cam.k)) / denom;
    const double u = cam.principalU + (s * d.x);
    const double v = cam.principalV + (s * d.y);
    outX = cam.centerX + (u * cam.cosR) - (v * cam.sinR);
    outY = cam.centerY + (u * cam.sinR) + (v * cam.cosR);
    return std::isfinite(outX) && std::isfinite(outY);
}

// Exact closed-form inverse of generalized stereographic projection onto the unit sphere S^2.
[[nodiscard]] PerspVec3 PerspUnprojectPoint(const PerspCamera& cam, double canvasX, double canvasY) noexcept {
    const double dx = canvasX - cam.centerX;
    const double dy = canvasY - cam.centerY;
    const double u = (dx * cam.cosR) + (dy * cam.sinR);
    const double v = (-dx * cam.sinR) + (dy * cam.cosR);
    const double invScale = 1.0 / (cam.f * (1.0 + cam.k));
    const double x = (u - cam.principalU) * invScale;
    const double y = (v - cam.principalV) * invScale;
    const double r2 = (x * x) + (y * y);
    const double disc = std::max(0.0, 1.0 + ((1.0 - (cam.k * cam.k)) * r2));
    const double dz = (-(cam.k * r2) + std::sqrt(disc)) / (1.0 + r2);
    const double factor = dz + cam.k;
    return PerspVec3{.x = x * factor, .y = y * factor, .z = dz};
}

[[nodiscard]] bool LineValid(const LineRuler& line) noexcept {
    if (!std::isfinite(line.ax) || !std::isfinite(line.ay) || !std::isfinite(line.bx) || !std::isfinite(line.by)) {
        return false;
    }
    const double dx = line.bx - line.ax;
    const double dy = line.by - line.ay;
    return (dx * dx) + (dy * dy) > kRulerEpsilon * kRulerEpsilon;
}

[[nodiscard]] bool RadialValid(const RadialSymmetry& radial) noexcept {
    return std::isfinite(radial.cx) && std::isfinite(radial.cy) && std::isfinite(radial.angle)
        && radial.count >= kRadialSymmetryMin && radial.count <= kRadialSymmetryMax;
}

[[nodiscard]] double PointToSegmentDistance(const LineRuler& seg, double x, double y) noexcept {
    const double dx = seg.bx - seg.ax;
    const double dy = seg.by - seg.ay;
    const double lenSq = (dx * dx) + (dy * dy);
    if (lenSq <= kRulerEpsilon * kRulerEpsilon) {
        return std::hypot(x - seg.ax, y - seg.ay);
    }
    const double t = std::clamp((((x - seg.ax) * dx) + ((y - seg.ay) * dy)) / lenSq, 0.0, 1.0);
    return std::hypot(x - (seg.ax + (t * dx)), y - (seg.ay + (t * dy)));
}

[[nodiscard]] double PointToInfiniteLineDistance(const LineRuler& line, double x, double y) noexcept {
    const double dx = line.bx - line.ax;
    const double dy = line.by - line.ay;
    const double lenSq = (dx * dx) + (dy * dy);
    if (lenSq <= kRulerEpsilon * kRulerEpsilon) {
        return std::numeric_limits<double>::infinity();
    }
    const double t = (((x - line.ax) * dx) + ((y - line.ay) * dy)) / lenSq;
    const double sx = line.ax + (t * dx);
    const double sy = line.ay + (t * dy);
    return std::hypot(x - sx, y - sy);
}

[[nodiscard]] double PointToRadialRaysDistance(const RadialSymmetry& radial, double x, double y) noexcept {
    const double vx = x - radial.cx;
    const double vy = y - radial.cy;
    const std::uint32_t count = std::clamp(radial.count, kRadialSymmetryMin, kRadialSymmetryMax);
    const double step = (2.0 * std::numbers::pi) / static_cast<double>(count);
    double best = std::numeric_limits<double>::infinity();
    for (std::uint32_t k = 0; k < count; ++k) {
        const double theta = radial.angle + (static_cast<double>(k) * step);
        const double ux = std::cos(theta);
        const double uy = std::sin(theta);
        const double t = std::max(0.0, (vx * ux) + (vy * uy));
        const double dist = std::hypot(vx - (t * ux), vy - (t * uy));
        best = std::min(best, dist);
    }
    return best;
}

} // namespace

std::vector<std::byte> RulersSerialize(std::span<const Ruler> rulers) noexcept {
    std::vector<std::byte> out;
    std::size_t total = 0;
    for (const Ruler& ruler : rulers) {
        switch (ruler.kind) {
            case RulerKind::Line:
            case RulerKind::SymmetryAxial:
                total += sizeof(RulerFileHeader) + sizeof(LineRulerFilePayloadV2);
                break;
            case RulerKind::SymmetryRadial:
                total += sizeof(RulerFileHeader) + sizeof(RadialSymmetryFilePayloadV2);
                break;
            case RulerKind::Perspective:
                total += sizeof(RulerFileHeader) + sizeof(PerspectiveRulerFilePayloadV2);
                break;
            case RulerKind::Count_:
                break;
        }
    }
    out.resize(total);
    std::size_t offset = 0;
    for (const Ruler& ruler : rulers) {
        switch (ruler.kind) {
            case RulerKind::Line:
            case RulerKind::SymmetryAxial: {
                const RulerFileHeader header{
                    .kind = std::to_underlying(ruler.kind),
                    .flags = ruler.enabled ? kRulerFlagEnabled : std::uint8_t{0},
                    .reserved = {},
                    .payloadBytes = sizeof(LineRulerFilePayloadV2),
                };
                const LineRulerFilePayloadV2 payload{
                    .ax = ruler.line.ax,
                    .ay = ruler.line.ay,
                    .bx = ruler.line.bx,
                    .by = ruler.line.by,
                    .color = ruler.color,
                };
                std::memcpy(out.data() + offset, &header, sizeof(header));
                offset += sizeof(header);
                std::memcpy(out.data() + offset, &payload, sizeof(payload));
                offset += sizeof(payload);
                break;
            }
            case RulerKind::SymmetryRadial: {
                const RulerFileHeader header{
                    .kind = std::to_underlying(ruler.kind),
                    .flags = ruler.enabled ? kRulerFlagEnabled : std::uint8_t{0},
                    .reserved = {},
                    .payloadBytes = sizeof(RadialSymmetryFilePayloadV2),
                };
                const RadialSymmetryFilePayloadV2 payload{
                    .cx = ruler.radial.cx,
                    .cy = ruler.radial.cy,
                    .angle = ruler.radial.angle,
                    .count = std::clamp(ruler.radial.count, kRadialSymmetryMin, kRadialSymmetryMax),
                    .color = ruler.color,
                };
                std::memcpy(out.data() + offset, &header, sizeof(header));
                offset += sizeof(header);
                std::memcpy(out.data() + offset, &payload, sizeof(payload));
                offset += sizeof(payload);
                break;
            }
            case RulerKind::Perspective: {
                const RulerFileHeader header{
                    .kind = std::to_underlying(ruler.kind),
                    .flags = ruler.enabled ? kRulerFlagEnabled : std::uint8_t{0},
                    .reserved = {},
                    .payloadBytes = sizeof(PerspectiveRulerFilePayloadV2),
                };
                PerspectiveRulerFilePayloadV2 payload{
                    .v1 =
                        PerspectiveRulerFilePayload{
                            .centerX = ruler.perspective.centerX,
                            .centerY = ruler.perspective.centerY,
                            .refSize = ruler.perspective.refSize,
                            .fovDegrees = ruler.perspective.fovDegrees,
                            .horizonOffset = ruler.perspective.horizonOffset,
                            .pitchDegrees = ruler.perspective.pitchDegrees,
                            .rollDegrees = ruler.perspective.rollDegrees,
                            .yawDegrees = ruler.perspective.yawDegrees,
                            .mode = std::to_underlying(ruler.perspective.mode),
                            .selectedAxis = ruler.perspective.selectedAxis,
                            .reserved =
                                {
                                    static_cast<std::uint8_t>(std::clamp(
                                        std::lround(ruler.perspective.gridDensity * 50.0), 0l, 200l)),
                                    std::uint8_t{1},
                                    0,
                                    0,
                                    0,
                                    0,
                                },
                            .axes = {},
                        },
                    .fisheye = ruler.perspective.fisheye,
                };
                for (std::size_t i = 0; i < kPerspectiveAxesMax; ++i) {
                    const PerspectiveAxis& a = ruler.perspective.axes[i];
                    payload.v1.axes[i] = PerspectiveAxisFilePayload{
                        .vpX = a.vpX,
                        .vpY = a.vpY,
                        .dirX = a.dirX,
                        .dirY = a.dirY,
                        .guideA = {.ax = a.guideA.ax, .ay = a.guideA.ay, .bx = a.guideA.bx, .by = a.guideA.by},
                        .guideB = {.ax = a.guideB.ax, .ay = a.guideB.ay, .bx = a.guideB.bx, .by = a.guideB.by},
                        .finite = a.finite ? std::uint8_t{1} : std::uint8_t{0},
                        .enabled = a.enabled ? std::uint8_t{1} : std::uint8_t{0},
                        .color = a.color.a != 0 ? a.color : PerspectiveAxisDefaultColor(static_cast<std::uint8_t>(i)),
                        .reserved = {},
                    };
                }
                std::memcpy(out.data() + offset, &header, sizeof(header));
                offset += sizeof(header);
                std::memcpy(out.data() + offset, &payload, sizeof(payload));
                offset += sizeof(payload);
                break;
            }
            case RulerKind::Count_:
                break;
        }
    }
    return out;
}

bool RulersDeserialize(std::span<const std::byte> data, std::vector<Ruler>& rulers) noexcept {
    std::vector<Ruler> parsed;
    std::size_t offset = 0;
    std::uint32_t nextId = 1;
    while (offset < data.size()) {
        if (data.size() - offset < sizeof(RulerFileHeader)) {
            return false;
        }
        RulerFileHeader header{};
        std::memcpy(&header, data.data() + offset, sizeof(header));
        offset += sizeof(header);
        if (data.size() - offset < header.payloadBytes) {
            return false;
        }
        const bool enabled = (header.flags & kRulerFlagEnabled) != 0;
        if (header.kind == std::to_underlying(RulerKind::Line)
            || header.kind == std::to_underlying(RulerKind::SymmetryAxial)) {
            const auto kind = static_cast<RulerKind>(header.kind);
            LineRuler line{};
            RulerColor color = RulerDefaultColor(kind);
            if (header.payloadBytes == sizeof(LineRulerFilePayloadV2)) {
                LineRulerFilePayloadV2 payload{};
                std::memcpy(&payload, data.data() + offset, sizeof(payload));
                offset += sizeof(payload);
                line = LineRuler{.ax = payload.ax, .ay = payload.ay, .bx = payload.bx, .by = payload.by};
                if (payload.color.a != 0) {
                    color = payload.color;
                }
            } else if (header.payloadBytes == sizeof(LineRulerFilePayload)) {
                LineRulerFilePayload payload{};
                std::memcpy(&payload, data.data() + offset, sizeof(payload));
                offset += sizeof(payload);
                line = LineRuler{.ax = payload.ax, .ay = payload.ay, .bx = payload.bx, .by = payload.by};
            } else {
                return false;
            }
            if (!LineValid(line)) {
                return false;
            }
            parsed.push_back(Ruler{
                .line = line,
                .radial = {},
                .perspective = {},
                .color = color,
                .id = nextId++,
                .kind = kind,
                .enabled = enabled,
                .selected = RulerIsSymmetry(kind) ? enabled : false,
            });
        } else if (header.kind == std::to_underlying(RulerKind::SymmetryRadial)) {
            if (header.payloadBytes != sizeof(RadialSymmetryFilePayloadV2)) {
                return false;
            }
            RadialSymmetryFilePayloadV2 payload{};
            std::memcpy(&payload, data.data() + offset, sizeof(payload));
            offset += sizeof(payload);
            const RadialSymmetry radial{
                .cx = payload.cx, .cy = payload.cy, .angle = payload.angle, .count = payload.count};
            if (!RadialValid(radial)) {
                return false;
            }
            const RulerColor color = payload.color.a != 0 ? payload.color : kRulerColorSymmetryDefault;
            parsed.push_back(Ruler{
                .line = {},
                .radial = radial,
                .perspective = {},
                .color = color,
                .id = nextId++,
                .kind = RulerKind::SymmetryRadial,
                .enabled = enabled,
                .selected = enabled,
            });
        } else if (header.kind == std::to_underlying(RulerKind::Perspective)) {
            PerspectiveRulerFilePayload payload{};
            double fisheye = 0.0;
            if (header.payloadBytes == sizeof(PerspectiveRulerFilePayloadV2)) {
                PerspectiveRulerFilePayloadV2 v2{};
                std::memcpy(&v2, data.data() + offset, sizeof(v2));
                offset += sizeof(v2);
                payload = v2.v1;
                fisheye = std::clamp(v2.fisheye, kPerspectiveFisheyeMin, kPerspectiveFisheyeMax);
            } else if (header.payloadBytes == sizeof(PerspectiveRulerFilePayload)) {
                std::memcpy(&payload, data.data() + offset, sizeof(payload));
                offset += sizeof(payload);
            } else {
                return false;
            }
            const double gridDensity = payload.reserved[1] == 1
                                         ? std::clamp(static_cast<double>(payload.reserved[0]) / 50.0,
                                                      kPerspectiveGridDensityMin, kPerspectiveGridDensityMax)
                                         : kPerspectiveGridDensityDefault;
            PerspectiveRuler rig{
                .centerX = payload.centerX,
                .centerY = payload.centerY,
                .refSize = payload.refSize,
                .fovDegrees = payload.fovDegrees,
                .horizonOffset = payload.horizonOffset,
                .pitchDegrees = payload.pitchDegrees,
                .rollDegrees = payload.rollDegrees,
                .yawDegrees = payload.yawDegrees,
                .fisheye = fisheye,
                .gridDensity = gridDensity,
                .mode = static_cast<PerspectiveMode>(payload.mode),
                .selectedAxis = payload.selectedAxis,
                .axes = {},
            };
            for (std::size_t i = 0; i < kPerspectiveAxesMax; ++i) {
                const PerspectiveAxisFilePayload& a = payload.axes[i];
                rig.axes[i] = PerspectiveAxis{
                    .vpX = a.vpX,
                    .vpY = a.vpY,
                    .dirX = a.dirX,
                    .dirY = a.dirY,
                    .guideA = {.ax = a.guideA.ax, .ay = a.guideA.ay, .bx = a.guideA.bx, .by = a.guideA.by},
                    .guideB = {.ax = a.guideB.ax, .ay = a.guideB.ay, .bx = a.guideB.bx, .by = a.guideB.by},
                    .color = a.color.a != 0 ? a.color : PerspectiveAxisDefaultColor(static_cast<std::uint8_t>(i)),
                    .finite = a.finite != 0,
                    .enabled = a.enabled != 0,
                };
            }
            if (!PerspectiveValid(rig)) {
                return false;
            }
            parsed.push_back(Ruler{
                .line = {},
                .radial = {},
                .perspective = rig,
                .color = kRulerColorLineDefault,
                .id = nextId++,
                .kind = RulerKind::Perspective,
                .enabled = enabled,
                .selected = false,
            });
        } else {
            // Skip unknown future ruler kinds cleanly using their recorded payload size.
            offset += header.payloadBytes;
        }
    }
    rulers = std::move(parsed);
    return true;
}

Ruler* RulerFind(std::vector<Ruler>& rulers, std::uint32_t id) noexcept {
    const auto found = std::ranges::find(rulers, id, &Ruler::id);
    return found == rulers.end() ? nullptr : &*found;
}

const Ruler* RulerFind(std::span<const Ruler> rulers, std::uint32_t id) noexcept {
    const auto found = std::ranges::find(rulers, id, &Ruler::id);
    return found == rulers.end() ? nullptr : &*found;
}

RulerSnap RulerSnapOne(const Ruler& ruler, double x, double y) noexcept {
    switch (ruler.kind) {
        case RulerKind::Line: {
            const double dx = ruler.line.bx - ruler.line.ax;
            const double dy = ruler.line.by - ruler.line.ay;
            const double lenSq = (dx * dx) + (dy * dy);
            if (lenSq <= kRulerEpsilon * kRulerEpsilon) {
                return {};
            }
            const double t = (((x - ruler.line.ax) * dx) + ((y - ruler.line.ay) * dy)) / lenSq;
            const double sx = ruler.line.ax + (t * dx);
            const double sy = ruler.line.ay + (t * dy);
            return RulerSnap{
                .x = sx,
                .y = sy,
                .distance = std::hypot(x - sx, y - sy),
                .id = ruler.id,
                .snapped = true,
            };
        }
        case RulerKind::SymmetryAxial:
        case RulerKind::SymmetryRadial:
        case RulerKind::Perspective:
        case RulerKind::Count_:
            break;
    }
    return {};
}

RulerSnap RulerSnapBest(std::span<const Ruler> rulers, double x, double y, double maxDistance) noexcept {
    RulerSnap best{};
    double bestDist = maxDistance < 0.0 ? std::numeric_limits<double>::infinity() : maxDistance;
    for (const Ruler& ruler : rulers) {
        if (!ruler.enabled || RulerIsSymmetry(ruler.kind)) {
            continue;
        }
        const RulerSnap candidate = RulerSnapOne(ruler, x, y);
        if (candidate.snapped && candidate.distance <= bestDist) {
            bestDist = candidate.distance;
            best = candidate;
        }
    }
    return best;
}

void RulerSymmetryCollect(std::span<const Ruler> rulers, std::vector<RulerSymmetryTransform>& out) noexcept {
    out.clear();
    for (const Ruler& ruler : rulers) {
        if (!ruler.enabled || !RulerIsSymmetry(ruler.kind)) {
            continue;
        }
        if (ruler.kind == RulerKind::SymmetryAxial) {
            const double dx = ruler.line.bx - ruler.line.ax;
            const double dy = ruler.line.by - ruler.line.ay;
            const double len = std::hypot(dx, dy);
            if (len <= kRulerEpsilon) {
                continue;
            }
            const double ux = dx / len;
            const double uy = dy / len;
            const double xx = (ux * ux) - (uy * uy);
            const double xy = 2.0 * ux * uy;
            const double yy = (uy * uy) - (ux * ux);
            out.push_back(RulerSymmetryTransform{
                .xx = xx,
                .xy = xy,
                .yx = xy,
                .yy = yy,
                .tx = ruler.line.ax - ((xx * ruler.line.ax) + (xy * ruler.line.ay)),
                .ty = ruler.line.ay - ((xy * ruler.line.ax) + (yy * ruler.line.ay)),
            });
        } else if (ruler.kind == RulerKind::SymmetryRadial) {
            const std::uint32_t count = std::clamp(ruler.radial.count, kRadialSymmetryMin, kRadialSymmetryMax);
            const double step = (2.0 * std::numbers::pi) / static_cast<double>(count);
            for (std::uint32_t k = 1; k < count; ++k) {
                const double theta = static_cast<double>(k) * step;
                const double c = std::cos(theta);
                const double s = std::sin(theta);
                out.push_back(RulerSymmetryTransform{
                    .xx = c,
                    .xy = -s,
                    .yx = s,
                    .yy = c,
                    .tx = ruler.radial.cx - ((c * ruler.radial.cx) - (s * ruler.radial.cy)),
                    .ty = ruler.radial.cy - ((s * ruler.radial.cx) + (c * ruler.radial.cy)),
                });
            }
        }
    }
}

RulerHit RulerHitTest(std::span<const Ruler> rulers, double x, double y, double handleReach, double lineReach,
                      double radialHandleDist) noexcept {
    // 1. Handles first: selected rulers before unselected, front to back.
    for (const bool wantSelected : {true, false}) {
        for (std::size_t i = rulers.size(); i > 0; --i) {
            const Ruler& ruler = rulers[i - 1];
            if (ruler.selected != wantSelected) {
                continue;
            }
            switch (ruler.kind) {
                case RulerKind::Line:
                case RulerKind::SymmetryAxial: {
                    const double distA = std::hypot(x - ruler.line.ax, y - ruler.line.ay);
                    const double distB = std::hypot(x - ruler.line.bx, y - ruler.line.by);
                    if (distA <= handleReach && distA <= distB) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Handle, .handleIndex = 0};
                    }
                    if (distB <= handleReach) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Handle, .handleIndex = 1};
                    }
                    break;
                }
                case RulerKind::SymmetryRadial: {
                    const double distCenter = std::hypot(x - ruler.radial.cx, y - ruler.radial.cy);
                    const double hx = ruler.radial.cx + (std::cos(ruler.radial.angle) * radialHandleDist);
                    const double hy = ruler.radial.cy + (std::sin(ruler.radial.angle) * radialHandleDist);
                    const double distRot = std::hypot(x - hx, y - hy);
                    if (distCenter <= handleReach && distCenter <= distRot) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Move, .handleIndex = 0};
                    }
                    if (distRot <= handleReach) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Handle, .handleIndex = 1};
                    }
                    break;
                }
                case RulerKind::Perspective: {
                    const PerspectiveRuler& rig = ruler.perspective;
                    // Vanishing point dots first.
                    double bestDist = handleReach;
                    std::uint8_t bestHandle = 0xFF;
                    RulerDragMode bestMode = RulerDragMode::None;
                    for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                        const PerspectiveAxis& axis = rig.axes[a];
                        if (!axis.enabled || !axis.finite) {
                            continue;
                        }
                        const double dist = std::hypot(x - axis.vpX, y - axis.vpY);
                        if (dist <= bestDist) {
                            bestDist = dist;
                            bestHandle = static_cast<std::uint8_t>(kPerspectiveHandleVpBase + a);
                            bestMode = RulerDragMode::Handle;
                        }
                    }
                    // Converging guide leg handles (when selected).
                    if (ruler.selected) {
                        for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                            const PerspectiveAxis& axis = rig.axes[a];
                            if (!axis.enabled) {
                                continue;
                            }
                            const std::array<PerspectivePoint, 4> pts = {{
                                {axis.guideA.ax, axis.guideA.ay},
                                {axis.guideA.bx, axis.guideA.by},
                                {axis.guideB.ax, axis.guideB.ay},
                                {axis.guideB.bx, axis.guideB.by},
                            }};
                            for (std::uint8_t p = 0; p < 4; ++p) {
                                const double dist = std::hypot(x - pts[p].x, y - pts[p].y);
                                if (dist <= bestDist) {
                                    bestDist = dist;
                                    bestHandle = static_cast<std::uint8_t>(kPerspectiveHandleGuideBase + (a * 4) + p);
                                    bestMode = RulerDragMode::Handle;
                                }
                            }
                        }
                    }
                    // Rig center handle (moves the whole rig).
                    const double distCenter = std::hypot(x - rig.centerX, y - rig.centerY);
                    if (distCenter <= bestDist) {
                        bestDist = distCenter;
                        bestHandle = kPerspectiveHandleCenter;
                        bestMode = RulerDragMode::Move;
                    }
                    if (bestMode != RulerDragMode::None) {
                        return RulerHit{.id = ruler.id, .mode = bestMode, .handleIndex = bestHandle};
                    }
                    break;
                }
                case RulerKind::Count_:
                    break;
            }
        }
    }
    // 2. Ruler bodies (lines/rays): selected rulers before unselected, front to back.
    for (const bool wantSelected : {true, false}) {
        for (std::size_t i = rulers.size(); i > 0; --i) {
            const Ruler& ruler = rulers[i - 1];
            if (ruler.selected != wantSelected) {
                continue;
            }
            switch (ruler.kind) {
                case RulerKind::Line:
                case RulerKind::SymmetryAxial:
                    if (PointToInfiniteLineDistance(ruler.line, x, y) <= lineReach) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Move, .handleIndex = 0};
                    }
                    break;
                case RulerKind::SymmetryRadial:
                    if (PointToRadialRaysDistance(ruler.radial, x, y) <= lineReach) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Move, .handleIndex = 0};
                    }
                    break;
                case RulerKind::Perspective: {
                    // Selected perspective guide-leg edges can be dragged directly to translate that leg.
                    if (ruler.selected) {
                        double bestDist = lineReach;
                        std::uint8_t bestHandle = 0xFF;
                        for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                            const PerspectiveAxis& axis = ruler.perspective.axes[a];
                            if (!axis.enabled) {
                                continue;
                            }
                            const double distA = PointToSegmentDistance(axis.guideA, x, y);
                            if (distA <= bestDist) {
                                bestDist = distA;
                                bestHandle = static_cast<std::uint8_t>(kPerspectiveHandleLegBase + (a * 2));
                            }
                            const double distB = PointToSegmentDistance(axis.guideB, x, y);
                            if (distB <= bestDist) {
                                bestDist = distB;
                                bestHandle = static_cast<std::uint8_t>(kPerspectiveHandleLegBase + (a * 2) + 1);
                            }
                        }
                        if (bestHandle != 0xFF) {
                            return RulerHit{.id = ruler.id, .mode = RulerDragMode::Handle, .handleIndex = bestHandle};
                        }
                    }
                    const LineRuler horizon = PerspectiveHorizonLine(ruler.perspective);
                    if (PointToInfiniteLineDistance(horizon, x, y) <= lineReach) {
                        return RulerHit{.id = ruler.id, .mode = RulerDragMode::Move, .handleIndex = 0};
                    }
                    break;
                }
                case RulerKind::Count_:
                    break;
            }
        }
    }
    return {};
}

void RulerAngleSnap(double anchorX, double anchorY, double& pointX, double& pointY, double stepRadians) noexcept {
    const double dx = pointX - anchorX;
    const double dy = pointY - anchorY;
    const double dist = std::hypot(dx, dy);
    if (dist <= kRulerEpsilon || stepRadians <= kRulerEpsilon) {
        return;
    }
    const double angle = std::atan2(dy, dx);
    const double snapped = std::round(angle / stepRadians) * stepRadians;
    pointX = anchorX + (std::cos(snapped) * dist);
    pointY = anchorY + (std::sin(snapped) * dist);
}

double RulerLineAngleDegrees(const LineRuler& line) noexcept {
    const double deg = std::atan2(line.by - line.ay, line.bx - line.ax) * (180.0 / std::numbers::pi);
    return deg == -0.0 ? 0.0 : deg;
}

bool RulerLineClipToRect(double ax, double ay, double bx, double by, double minX, double minY, double maxX, double maxY,
                         double& outX0, double& outY0, double& outX1, double& outY1) noexcept {
    const double dx = bx - ax;
    const double dy = by - ay;
    if ((dx * dx) + (dy * dy) <= kRulerEpsilon * kRulerEpsilon) {
        return false;
    }
    double tMin = -std::numeric_limits<double>::infinity();
    double tMax = std::numeric_limits<double>::infinity();

    const auto clipAxis = [&](double p, double d, double lo, double hi) noexcept -> bool {
        if (std::abs(d) <= kRulerEpsilon) {
            return p >= lo && p <= hi;
        }
        double t0 = (lo - p) / d;
        double t1 = (hi - p) / d;
        if (t0 > t1) {
            std::swap(t0, t1);
        }
        tMin = std::max(tMin, t0);
        tMax = std::min(tMax, t1);
        return tMin <= tMax;
    };

    if (!clipAxis(ax, dx, minX, maxX) || !clipAxis(ay, dy, minY, maxY)) {
        return false;
    }
    if (!std::isfinite(tMin) || !std::isfinite(tMax)) {
        return false;
    }
    outX0 = ax + (tMin * dx);
    outY0 = ay + (tMin * dy);
    outX1 = ax + (tMax * dx);
    outY1 = ay + (tMax * dy);
    return true;
}

bool RulerRayClipToRect(double ox, double oy, double dx, double dy, double minX, double minY, double maxX, double maxY,
                        double& outX0, double& outY0, double& outX1, double& outY1) noexcept {
    if ((dx * dx) + (dy * dy) <= kRulerEpsilon * kRulerEpsilon) {
        return false;
    }
    double tMin = 0.0;
    double tMax = std::numeric_limits<double>::infinity();

    const auto clipAxis = [&](double p, double d, double lo, double hi) noexcept -> bool {
        if (std::abs(d) <= kRulerEpsilon) {
            return p >= lo && p <= hi;
        }
        double t0 = (lo - p) / d;
        double t1 = (hi - p) / d;
        if (t0 > t1) {
            std::swap(t0, t1);
        }
        tMin = std::max(tMin, t0);
        tMax = std::min(tMax, t1);
        return tMin <= tMax;
    };

    if (!clipAxis(ox, dx, minX, maxX) || !clipAxis(oy, dy, minY, maxY)) {
        return false;
    }
    if (!std::isfinite(tMin) || !std::isfinite(tMax)) {
        return false;
    }
    outX0 = ox + (tMin * dx);
    outY0 = oy + (tMin * dy);
    outX1 = ox + (tMax * dx);
    outY1 = oy + (tMax * dy);
    return true;
}

void PerspectiveAxisSyncGuides(PerspectiveAxis& axis, double centerX, double centerY, double refSize) noexcept {
    const double span = std::max(refSize, 100.0);
    const double segLen = span * 0.16;
    const double lateral = span * 0.18;
    const double back = span * 0.08;

    if (axis.finite) {
        const double vx = axis.vpX - centerX;
        const double vy = axis.vpY - centerY;
        const double dist = std::hypot(vx, vy);
        if (dist > span * 0.12) {
            const double ux = vx / dist;
            const double uy = vy / dist;
            const double nx = -uy;
            const double ny = ux;
            const auto makeLeg = [&](double side) noexcept -> LineRuler {
                const double ax = centerX + (nx * lateral * side) - (ux * back);
                const double ay = centerY + (ny * lateral * side) - (uy * back);
                const double dx = axis.vpX - ax;
                const double dy = axis.vpY - ay;
                const double d = std::max(std::hypot(dx, dy), kRulerEpsilon);
                const double len = std::min(segLen, d * 0.55);
                return LineRuler{
                    .ax = ax,
                    .ay = ay,
                    .bx = ax + ((dx / d) * len),
                    .by = ay + ((dy / d) * len),
                };
            };
            axis.guideA = makeLeg(1.0);
            axis.guideB = makeLeg(-1.0);
        } else {
            // VP is close to canvas center (e.g. 1-Point center VP): place two converging legs neatly to the left.
            const auto makeLeg = [&](double side) noexcept -> LineRuler {
                const double ax = axis.vpX - (span * 0.24);
                const double ay = axis.vpY + (side * span * 0.14);
                const double dx = axis.vpX - ax;
                const double dy = axis.vpY - ay;
                const double d = std::max(std::hypot(dx, dy), kRulerEpsilon);
                const double len = std::min(segLen, d * 0.55);
                return LineRuler{
                    .ax = ax,
                    .ay = ay,
                    .bx = ax + ((dx / d) * len),
                    .by = ay + ((dy / d) * len),
                };
            };
            axis.guideA = makeLeg(-1.0);
            axis.guideB = makeLeg(1.0);
        }
    } else {
        const double d = std::max(std::hypot(axis.dirX, axis.dirY), kRulerEpsilon);
        const double ux = axis.dirX / d;
        const double uy = axis.dirY / d;
        const double nx = -uy;
        const double ny = ux;
        const auto makeLeg = [&](double side) noexcept -> LineRuler {
            const double ax = centerX + (nx * lateral * side) - (ux * (segLen * 0.5));
            const double ay = centerY + (ny * lateral * side) - (uy * (segLen * 0.5));
            return LineRuler{
                .ax = ax,
                .ay = ay,
                .bx = ax + (ux * segLen),
                .by = ay + (uy * segLen),
            };
        };
        axis.guideA = makeLeg(1.0);
        axis.guideB = makeLeg(-1.0);
    }
}

void PerspectiveRigRebuild(PerspectiveRuler& rig) noexcept {
    rig.refSize = std::max(rig.refSize, 100.0);
    rig.fovDegrees = std::clamp(rig.fovDegrees, kPerspectiveFovMin, kPerspectiveFovMax);
    rig.horizonOffset = std::clamp(rig.horizonOffset, kPerspectiveHorizonMin, kPerspectiveHorizonMax);
    rig.pitchDegrees = std::clamp(rig.pitchDegrees, kPerspectivePitchMin, kPerspectivePitchMax);
    rig.rollDegrees = std::clamp(rig.rollDegrees, kPerspectiveRollMin, kPerspectiveRollMax);
    rig.yawDegrees = std::clamp(rig.yawDegrees, kPerspectiveYawMin, kPerspectiveYawMax);
    rig.fisheye = std::clamp(rig.fisheye, kPerspectiveFisheyeMin, kPerspectiveFisheyeMax);
    rig.gridDensity = std::clamp(rig.gridDensity, kPerspectiveGridDensityMin, kPerspectiveGridDensityMax);

    const double f = PerspectiveFocalLength(rig);
    const double rollRad = rig.rollDegrees * (std::numbers::pi / 180.0);
    const double ux = std::cos(rollRad);
    const double uy = std::sin(rollRad);
    const double vx = -uy;
    const double vy = ux;

    const auto toCanvas = [&](double localU, double localV) noexcept -> PerspectivePoint {
        return PerspectivePoint{
            .x = rig.centerX + (localU * ux) + (localV * vx),
            .y = rig.centerY + (localU * uy) + (localV * vy),
        };
    };

    const std::array<bool, kPerspectiveAxesMax> prevEnabled = {
        rig.axes[0].enabled,
        rig.axes[1].enabled,
        rig.axes[2].enabled,
    };
    const std::array<RulerColor, kPerspectiveAxesMax> prevColors = {
        rig.axes[0].color.a != 0 ? rig.axes[0].color : kRulerColorAxisXDefault,
        rig.axes[1].color.a != 0 ? rig.axes[1].color : kRulerColorAxisYDefault,
        rig.axes[2].color.a != 0 ? rig.axes[2].color : kRulerColorAxisZDefault,
    };

    // Axis mapping across all modes: 0 = X (Right, Red), 1 = Y (Up, Green), 2 = Z (Forward, Blue).
    if (rig.mode == PerspectiveMode::OnePoint) {
        const double hV = rig.horizonOffset * rig.refSize;
        const double yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
        const double vpU = std::tan(std::clamp(yawRad, -1.2, 1.2)) * f * 0.5;
        const PerspectivePoint vpZ = toCanvas(vpU, hV);
        rig.axes[0] = PerspectiveAxis{.vpX = 0.0,
                                      .vpY = 0.0,
                                      .dirX = ux,
                                      .dirY = uy,
                                      .color = prevColors[0],
                                      .finite = false,
                                      .enabled = prevEnabled[0]};
        rig.axes[1] = PerspectiveAxis{.vpX = 0.0,
                                      .vpY = 0.0,
                                      .dirX = vx,
                                      .dirY = vy,
                                      .color = prevColors[1],
                                      .finite = false,
                                      .enabled = prevEnabled[1]};
        rig.axes[2] = PerspectiveAxis{.vpX = vpZ.x,
                                      .vpY = vpZ.y,
                                      .dirX = ux,
                                      .dirY = uy,
                                      .color = prevColors[2],
                                      .finite = true,
                                      .enabled = prevEnabled[2]};
    } else if (rig.mode == PerspectiveMode::TwoPoint) {
        const double hV = rig.horizonOffset * rig.refSize;
        const double yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
        const double s = std::sin(yawRad);
        const double c = std::cos(yawRad);
        // Orthogonal horizontal vanishing points: X = -f * cot(yaw), Z = +f * tan(yaw), Y = vertical parallels.
        if (std::abs(s) > 1e-3) {
            const PerspectivePoint vpX = toCanvas(-f * (c / s), hV);
            rig.axes[0] = PerspectiveAxis{.vpX = vpX.x,
                                          .vpY = vpX.y,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[0],
                                          .finite = true,
                                          .enabled = prevEnabled[0]};
        } else {
            rig.axes[0] = PerspectiveAxis{.vpX = 0.0,
                                          .vpY = 0.0,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[0],
                                          .finite = false,
                                          .enabled = prevEnabled[0]};
        }
        rig.axes[1] = PerspectiveAxis{.vpX = 0.0,
                                      .vpY = 0.0,
                                      .dirX = vx,
                                      .dirY = vy,
                                      .color = prevColors[1],
                                      .finite = false,
                                      .enabled = prevEnabled[1]};
        if (std::abs(c) > 1e-3) {
            const PerspectivePoint vpZ = toCanvas(f * (s / c), hV);
            rig.axes[2] = PerspectiveAxis{.vpX = vpZ.x,
                                          .vpY = vpZ.y,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[2],
                                          .finite = true,
                                          .enabled = prevEnabled[2]};
        } else {
            rig.axes[2] = PerspectiveAxis{.vpX = 0.0,
                                          .vpY = 0.0,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[2],
                                          .finite = false,
                                          .enabled = prevEnabled[2]};
        }
    } else {
        // Three-Point perspective: X & Z on horizon, Y = vertical zenith/nadir VP determined by pitch.
        const double pitchRad = rig.pitchDegrees * (std::numbers::pi / 180.0);
        const double cosP = std::max(std::cos(pitchRad), 1e-3);
        const double sinP = std::sin(pitchRad);
        const double hV = -f * (sinP / cosP);
        const double yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
        const double s = std::sin(yawRad);
        const double c = std::cos(yawRad);

        if (std::abs(s) > 1e-3) {
            const PerspectivePoint vpX = toCanvas((-f * (c / s)) / cosP, hV);
            rig.axes[0] = PerspectiveAxis{.vpX = vpX.x,
                                          .vpY = vpX.y,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[0],
                                          .finite = true,
                                          .enabled = prevEnabled[0]};
        } else {
            rig.axes[0] = PerspectiveAxis{.vpX = 0.0,
                                          .vpY = 0.0,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[0],
                                          .finite = false,
                                          .enabled = prevEnabled[0]};
        }
        if (std::abs(sinP) > 1e-3) {
            const PerspectivePoint vpY = toCanvas(0.0, f * (cosP / sinP));
            rig.axes[1] = PerspectiveAxis{.vpX = vpY.x,
                                          .vpY = vpY.y,
                                          .dirX = vx,
                                          .dirY = vy,
                                          .color = prevColors[1],
                                          .finite = true,
                                          .enabled = prevEnabled[1]};
        } else {
            rig.axes[1] = PerspectiveAxis{.vpX = 0.0,
                                          .vpY = 0.0,
                                          .dirX = vx,
                                          .dirY = vy,
                                          .color = prevColors[1],
                                          .finite = false,
                                          .enabled = prevEnabled[1]};
        }
        if (std::abs(c) > 1e-3) {
            const PerspectivePoint vpZ = toCanvas((f * (s / c)) / cosP, hV);
            rig.axes[2] = PerspectiveAxis{.vpX = vpZ.x,
                                          .vpY = vpZ.y,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[2],
                                          .finite = true,
                                          .enabled = prevEnabled[2]};
        } else {
            rig.axes[2] = PerspectiveAxis{.vpX = 0.0,
                                          .vpY = 0.0,
                                          .dirX = ux,
                                          .dirY = uy,
                                          .color = prevColors[2],
                                          .finite = false,
                                          .enabled = prevEnabled[2]};
        }
    }

    for (PerspectiveAxis& axis : rig.axes) {
        PerspectiveAxisSyncGuides(axis, rig.centerX, rig.centerY, rig.refSize);
    }
}

void PerspectiveAxisUpdateFromGuides(PerspectiveAxis& axis) noexcept {
    const double dax = axis.guideA.bx - axis.guideA.ax;
    const double day = axis.guideA.by - axis.guideA.ay;
    const double dbx = axis.guideB.bx - axis.guideB.ax;
    const double dby = axis.guideB.by - axis.guideB.ay;
    const double lenA = std::hypot(dax, day);
    const double lenB = std::hypot(dbx, dby);
    if (lenA <= kRulerEpsilon || lenB <= kRulerEpsilon) {
        return;
    }
    const double cross = (dax * dby) - (day * dbx);
    const double sinAngle = std::abs(cross) / (lenA * lenB);
    // Nearly parallel guide legs represent a vanishing point at infinity.
    if (sinAngle < 1e-4) {
        axis.finite = false;
        axis.dirX = dax / lenA;
        axis.dirY = day / lenA;
        return;
    }
    const double dx = axis.guideB.ax - axis.guideA.ax;
    const double dy = axis.guideB.ay - axis.guideA.ay;
    const double t = ((dx * dby) - (dy * dbx)) / cross;
    const double ix = axis.guideA.ax + (t * dax);
    const double iy = axis.guideA.ay + (t * day);
    if (!std::isfinite(ix) || !std::isfinite(iy)) {
        axis.finite = false;
        axis.dirX = dax / lenA;
        axis.dirY = day / lenA;
        return;
    }
    axis.finite = true;
    axis.vpX = ix;
    axis.vpY = iy;
}

void PerspectiveAxisSetVp(PerspectiveAxis& axis, double vpX, double vpY) noexcept {
    axis.finite = true;
    axis.vpX = vpX;
    axis.vpY = vpY;
    const auto realign = [&](LineRuler& leg) noexcept {
        const double segLen = std::max(std::hypot(leg.bx - leg.ax, leg.by - leg.ay), 1.0);
        const double dx = vpX - leg.ax;
        const double dy = vpY - leg.ay;
        const double d = std::hypot(dx, dy);
        if (d > kRulerEpsilon) {
            const double len = std::min(segLen, d * 0.85);
            leg.bx = leg.ax + ((dx / d) * len);
            leg.by = leg.ay + ((dy / d) * len);
        }
    };
    realign(axis.guideA);
    realign(axis.guideB);
}

void PerspectiveRigTranslate(PerspectiveRuler& rig, double dx, double dy) noexcept {
    rig.centerX += dx;
    rig.centerY += dy;
    for (PerspectiveAxis& axis : rig.axes) {
        if (axis.finite) {
            axis.vpX += dx;
            axis.vpY += dy;
        }
        axis.guideA.ax += dx;
        axis.guideA.ay += dy;
        axis.guideA.bx += dx;
        axis.guideA.by += dy;
        axis.guideB.ax += dx;
        axis.guideB.ay += dy;
        axis.guideB.bx += dx;
        axis.guideB.by += dy;
    }
}

void PerspectiveRigRotateYaw(PerspectiveRuler& rig, double deltaYawDegrees) noexcept {
    rig.yawDegrees = std::clamp(rig.yawDegrees + deltaYawDegrees, kPerspectiveYawMin, kPerspectiveYawMax);
    PerspectiveRigRebuild(rig);
}

void PerspectiveSyncParamsFromAxes(PerspectiveRuler& rig) noexcept {
    const double span = std::max(rig.refSize, 100.0);
    const double curF = PerspectiveFocalLength(rig);

    const auto wrapRoll = [](double rad) noexcept -> double {
        double deg = rad * (180.0 / std::numbers::pi);
        while (deg > 90.0) {
            deg -= 180.0;
        }
        while (deg < -90.0) {
            deg += 180.0;
        }
        return std::clamp(deg, kPerspectiveRollMin, kPerspectiveRollMax);
    };

    if (rig.mode == PerspectiveMode::OnePoint) {
        if (!rig.axes[0].finite) {
            const double len = std::hypot(rig.axes[0].dirX, rig.axes[0].dirY);
            if (len > kRulerEpsilon) {
                rig.rollDegrees = wrapRoll(std::atan2(rig.axes[0].dirY, rig.axes[0].dirX));
            }
        }
        const double rollRad = rig.rollDegrees * (std::numbers::pi / 180.0);
        const double ux = std::cos(rollRad);
        const double uy = std::sin(rollRad);
        const double vx = -uy;
        const double vy = ux;
        if (rig.axes[2].finite) {
            const double dx = rig.axes[2].vpX - rig.centerX;
            const double dy = rig.axes[2].vpY - rig.centerY;
            const double uZ = (dx * ux) + (dy * uy);
            const double vZ = (dx * vx) + (dy * vy);
            rig.horizonOffset = std::clamp(vZ / span, kPerspectiveHorizonMin, kPerspectiveHorizonMax);
            const double yawRad = std::atan2(uZ, std::max(curF * 0.5, 1.0));
            rig.yawDegrees = std::clamp(yawRad * (180.0 / std::numbers::pi), kPerspectiveYawMin, kPerspectiveYawMax);
        }
        return;
    }

    // 2-Point and 3-Point: X = axes[0], Y = axes[1], Z = axes[2].
    const PerspectiveAxis& axX = rig.axes[0];
    const PerspectiveAxis& axY = rig.axes[1];
    const PerspectiveAxis& axZ = rig.axes[2];

    if (axX.finite && axZ.finite) {
        const double hdx = axZ.vpX - axX.vpX;
        const double hdy = axZ.vpY - axX.vpY;
        if (std::hypot(hdx, hdy) > kRulerEpsilon) {
            rig.rollDegrees = wrapRoll(std::atan2(hdy, hdx));
        }
    }

    const double rollRad = rig.rollDegrees * (std::numbers::pi / 180.0);
    const double ux = std::cos(rollRad);
    const double uy = std::sin(rollRad);
    const double vx = -uy;
    const double vy = ux;

    const double uX = axX.finite ? ((axX.vpX - rig.centerX) * ux) + ((axX.vpY - rig.centerY) * uy) : 0.0;
    const double uZ = axZ.finite ? ((axZ.vpX - rig.centerX) * ux) + ((axZ.vpY - rig.centerY) * uy) : 0.0;
    const double hV = axX.finite ? ((axX.vpX - rig.centerX) * vx) + ((axX.vpY - rig.centerY) * vy)
                    : axZ.finite ? ((axZ.vpX - rig.centerX) * vx) + ((axZ.vpY - rig.centerY) * vy)
                                 : rig.horizonOffset * span;

    if (rig.mode == PerspectiveMode::TwoPoint) {
        rig.horizonOffset = std::clamp(hV / span, kPerspectiveHorizonMin, kPerspectiveHorizonMax);
        double f = curF;
        if (axX.finite && axZ.finite && (uX * uZ) < -1.0) {
            f = std::sqrt(-uX * uZ);
            const double fovDeg = 2.0 * std::atan2(span * 0.5, f) * (180.0 / std::numbers::pi);
            rig.fovDegrees = std::clamp(fovDeg, kPerspectiveFovMin, kPerspectiveFovMax);
        }
        if (axZ.finite) {
            const double yawDeg = std::atan2(uZ, std::max(f, 1.0)) * (180.0 / std::numbers::pi);
            rig.yawDegrees = std::clamp(yawDeg, kPerspectiveYawMin, kPerspectiveYawMax);
        } else if (axX.finite) {
            const double yawDeg = std::atan2(-std::max(f, 1.0), uX) * (180.0 / std::numbers::pi);
            rig.yawDegrees = std::clamp(yawDeg, kPerspectiveYawMin, kPerspectiveYawMax);
        }
        return;
    }

    // Three-Point: hV = -f * tan(pitch), yV = +f * cot(pitch) => hV * yV = -f^2.
    double f = curF;
    if (axY.finite) {
        const double yV = ((axY.vpX - rig.centerX) * vx) + ((axY.vpY - rig.centerY) * vy);
        if ((hV * yV) < -1.0) {
            f = std::sqrt(-hV * yV);
            const double fovDeg = 2.0 * std::atan2(span * 0.5, f) * (180.0 / std::numbers::pi);
            rig.fovDegrees = std::clamp(fovDeg, kPerspectiveFovMin, kPerspectiveFovMax);
        }
    }
    const double pitchRad = std::atan2(-hV, std::max(f, 1.0));
    rig.pitchDegrees = std::clamp(pitchRad * (180.0 / std::numbers::pi), kPerspectivePitchMin, kPerspectivePitchMax);
    const double cosP = std::max(std::cos(rig.pitchDegrees * (std::numbers::pi / 180.0)), 1e-3);
    if (axZ.finite) {
        const double yawDeg = std::atan2(uZ * cosP, std::max(f, 1.0)) * (180.0 / std::numbers::pi);
        rig.yawDegrees = std::clamp(yawDeg, kPerspectiveYawMin, kPerspectiveYawMax);
    } else if (axX.finite) {
        const double yawDeg = std::atan2(-std::max(f, 1.0), uX * cosP) * (180.0 / std::numbers::pi);
        rig.yawDegrees = std::clamp(yawDeg, kPerspectiveYawMin, kPerspectiveYawMax);
    }
}

LineRuler PerspectiveHorizonLine(const PerspectiveRuler& rig) noexcept {
    // In 2P/3P, if both horizontal VPs (X = axes[0], Z = axes[2]) are finite and distinct, the horizon passes directly
    // through them (preserving manual edits to the VPs). Otherwise derive it from the camera parameters.
    if (rig.mode != PerspectiveMode::OnePoint && rig.axes[0].finite && rig.axes[2].finite) {
        const double dist = std::hypot(rig.axes[2].vpX - rig.axes[0].vpX, rig.axes[2].vpY - rig.axes[0].vpY);
        if (dist > kRulerEpsilon) {
            return LineRuler{
                .ax = rig.axes[0].vpX, .ay = rig.axes[0].vpY, .bx = rig.axes[2].vpX, .by = rig.axes[2].vpY};
        }
    }
    const double rollRad = rig.rollDegrees * (std::numbers::pi / 180.0);
    const double ux = std::cos(rollRad);
    const double uy = std::sin(rollRad);
    const double vx = -uy;
    const double vy = ux;
    double hx = rig.centerX;
    double hy = rig.centerY;
    if (rig.mode == PerspectiveMode::OnePoint && rig.axes[2].finite) {
        hx = rig.axes[2].vpX;
        hy = rig.axes[2].vpY;
    } else if (rig.mode == PerspectiveMode::ThreePoint) {
        const double f = PerspectiveFocalLength(rig);
        const double pitchRad = rig.pitchDegrees * (std::numbers::pi / 180.0);
        const double hV = -f * std::tan(pitchRad);
        hx += hV * vx;
        hy += hV * vy;
    } else {
        const double hV = rig.horizonOffset * rig.refSize;
        hx += hV * vx;
        hy += hV * vy;
    }
    const double half = std::max(rig.refSize, 100.0) * 0.5;
    return LineRuler{
        .ax = hx - (ux * half),
        .ay = hy - (uy * half),
        .bx = hx + (ux * half),
        .by = hy + (uy * half),
    };
}

PerspectiveAxisTangentResult PerspectiveAxisTangent(const PerspectiveRuler& rig, std::uint8_t axisIndex, double knotX,
                                                    double knotY) noexcept {
    if (axisIndex >= kPerspectiveAxesMax) {
        return {};
    }
    const PerspectiveAxis& axis = rig.axes[axisIndex];
    if (!axis.enabled) {
        return {};
    }
    if (rig.fisheye > 1e-4) {
        const PerspCamera cam = PerspCameraFromRig(rig);
        const PerspVec3 p0 = PerspUnprojectPoint(cam, knotX, knotY);
        const PerspVec3 ea = cam.axes[axisIndex];
        const double dot = (ea.x * p0.x) + (ea.y * p0.y) + (ea.z * p0.z);
        PerspVec3 t{ea.x - (dot * p0.x), ea.y - (dot * p0.y), ea.z - (dot * p0.z)};
        const double tLen = std::hypot(t.x, t.y, t.z);
        if (tLen <= kRulerEpsilon) {
            return {};
        }
        t.x /= tLen;
        t.y /= tLen;
        t.z /= tLen;
        constexpr double eps = 1e-3;
        const double ce = std::cos(eps);
        const double se = std::sin(eps);
        double xPlus = 0.0;
        double yPlus = 0.0;
        double xMinus = 0.0;
        double yMinus = 0.0;
        if (!PerspProjectDir(cam, {(p0.x * ce) + (t.x * se), (p0.y * ce) + (t.y * se), (p0.z * ce) + (t.z * se)},
                             xPlus, yPlus)
            || !PerspProjectDir(cam, {(p0.x * ce) - (t.x * se), (p0.y * ce) - (t.y * se), (p0.z * ce) - (t.z * se)},
                                xMinus, yMinus)) {
            return {};
        }
        const double dx = xPlus - xMinus;
        const double dy = yPlus - yMinus;
        const double len = std::hypot(dx, dy);
        if (len <= kRulerEpsilon) {
            return {};
        }
        return PerspectiveAxisTangentResult{.dx = dx / len, .dy = dy / len, .valid = true};
    }
    if (axis.finite) {
        const double dx = axis.vpX - knotX;
        const double dy = axis.vpY - knotY;
        const double len = std::hypot(dx, dy);
        if (len <= kRulerEpsilon) {
            return {};
        }
        return PerspectiveAxisTangentResult{.dx = dx / len, .dy = dy / len, .valid = true};
    }
    const double len = std::hypot(axis.dirX, axis.dirY);
    if (len <= kRulerEpsilon) {
        return {};
    }
    return PerspectiveAxisTangentResult{.dx = axis.dirX / len, .dy = axis.dirY / len, .valid = true};
}

std::uint8_t PerspectivePickAxis(const PerspectiveRuler& rig, double knotX, double knotY, double curX,
                                 double curY) noexcept {
    const double mx = curX - knotX;
    const double my = curY - knotY;
    const double mLen = std::hypot(mx, my);
    if (mLen <= kRulerEpsilon) {
        return kPerspectiveAxisNone;
    }
    const double mux = mx / mLen;
    const double muy = my / mLen;
    double bestCos = -1.0;
    std::uint8_t bestAxis = kPerspectiveAxisNone;
    for (std::uint8_t i = 0; i < kPerspectiveAxesMax; ++i) {
        const PerspectiveAxisTangentResult tan = PerspectiveAxisTangent(rig, i, knotX, knotY);
        if (!tan.valid) {
            continue;
        }
        const double alignment = std::abs((mux * tan.dx) + (muy * tan.dy));
        if (alignment > bestCos) {
            bestCos = alignment;
            bestAxis = i;
        }
    }
    return bestAxis;
}

RulerSnap PerspectiveSnapAxis(const Ruler& ruler, std::uint8_t axisIndex, double knotX, double knotY, double x,
                              double y) noexcept {
    if (ruler.kind != RulerKind::Perspective || axisIndex >= kPerspectiveAxesMax
        || !ruler.perspective.axes[axisIndex].enabled) {
        return {};
    }
    if (ruler.perspective.fisheye > 1e-4) {
        const PerspCamera cam = PerspCameraFromRig(ruler.perspective);
        const PerspVec3 p0 = PerspUnprojectPoint(cam, knotX, knotY);
        const PerspVec3 ea = cam.axes[axisIndex];
        // Great-circle plane normal n = normalize(p0 x ea).
        PerspVec3 n{(p0.y * ea.z) - (p0.z * ea.y), (p0.z * ea.x) - (p0.x * ea.z), (p0.x * ea.y) - (p0.y * ea.x)};
        const double nLen = std::hypot(n.x, n.y, n.z);
        if (nLen <= kRulerEpsilon) {
            return {};
        }
        n.x /= nLen;
        n.y /= nLen;
        n.z /= nLen;
        const PerspVec3 q = PerspUnprojectPoint(cam, x, y);
        const double qn = (q.x * n.x) + (q.y * n.y) + (q.z * n.z);
        PerspVec3 qs{q.x - (qn * n.x), q.y - (qn * n.y), q.z - (qn * n.z)};
        const double qLen = std::hypot(qs.x, qs.y, qs.z);
        if (qLen <= kRulerEpsilon) {
            return {};
        }
        qs.x /= qLen;
        qs.y /= qLen;
        qs.z /= qLen;
        double sx = 0.0;
        double sy = 0.0;
        if (!PerspProjectDir(cam, qs, sx, sy)) {
            return {};
        }
        return RulerSnap{
            .x = sx,
            .y = sy,
            .distance = std::hypot(x - sx, y - sy),
            .id = ruler.id,
            .snapped = true,
        };
    }
    const PerspectiveAxisTangentResult tan = PerspectiveAxisTangent(ruler.perspective, axisIndex, knotX, knotY);
    if (!tan.valid) {
        return {};
    }
    const double t = ((x - knotX) * tan.dx) + ((y - knotY) * tan.dy);
    const double sx = knotX + (t * tan.dx);
    const double sy = knotY + (t * tan.dy);
    return RulerSnap{
        .x = sx,
        .y = sy,
        .distance = std::hypot(x - sx, y - sy),
        .id = ruler.id,
        .snapped = true,
    };
}

void PerspectiveEvaluateCurve(const PerspectiveRuler& rig, std::uint8_t axisIndex, double knotX, double knotY,
                              double minX, double minY, double maxX, double maxY,
                              std::vector<PerspectiveGuideSegment>& out) noexcept {
    out.clear();
    if (axisIndex >= kPerspectiveAxesMax || !rig.axes[axisIndex].enabled) {
        return;
    }
    if (rig.fisheye > 1e-4) {
        const PerspCamera cam = PerspCameraFromRig(rig);
        const PerspVec3 p0 = PerspUnprojectPoint(cam, knotX, knotY);
        const PerspVec3 ea = cam.axes[axisIndex];
        const double dot = (ea.x * p0.x) + (ea.y * p0.y) + (ea.z * p0.z);
        PerspVec3 t{ea.x - (dot * p0.x), ea.y - (dot * p0.y), ea.z - (dot * p0.z)};
        const double tLen = std::hypot(t.x, t.y, t.z);
        if (tLen <= kRulerEpsilon) {
            return;
        }
        t.x /= tLen;
        t.y /= tLen;
        t.z /= tLen;
        const double marginX = (maxX - minX) * 0.25;
        const double marginY = (maxY - minY) * 0.25;
        const double loX = minX - marginX;
        const double hiX = maxX + marginX;
        const double loY = minY - marginY;
        const double hiY = maxY + marginY;
        // Adapt angular span to the requested box using local projected speed so small boxes (like the cursor
        // crosshair at any zoom level) always get dense samples along X, Y, and Z.
        constexpr double kEps = 1e-3;
        const double ce = std::cos(kEps);
        const double se = std::sin(kEps);
        double ex = 0.0;
        double ey = 0.0;
        double localSpeed = cam.f * (1.0 + cam.k);
        if (PerspProjectDir(cam, {(p0.x * ce) + (t.x * se), (p0.y * ce) + (t.y * se), (p0.z * ce) + (t.z * se)}, ex,
                            ey)) {
            const double d = std::hypot(ex - knotX, ey - knotY);
            if (d > 1e-6) {
                localSpeed = d / kEps;
            }
        }
        const double boxDiag = std::hypot(maxX - minX, maxY - minY);
        const double phiMax = (boxDiag > 0.0 && localSpeed > 1e-3 && boxDiag < localSpeed * 1.5)
                                ? std::clamp((boxDiag * 1.35) / localSpeed, 0.002, std::numbers::pi * 0.92)
                                : (std::numbers::pi * 0.92);
        const int steps = phiMax < 0.5 ? 48 : 96;
        PerspectiveGuideSegment seg;
        seg.points.reserve(static_cast<std::size_t>(steps) + 1);
        for (int i = 0; i <= steps; ++i) {
            const double frac = ((static_cast<double>(i) / static_cast<double>(steps)) * 2.0) - 1.0;
            const double phi = frac * phiMax;
            const double cp = std::cos(phi);
            const double sp = std::sin(phi);
            double px = 0.0;
            double py = 0.0;
            const bool ok =
                PerspProjectDir(cam, {(p0.x * cp) + (t.x * sp), (p0.y * cp) + (t.y * sp), (p0.z * cp) + (t.z * sp)}, px,
                                py)
                && px >= loX && px <= hiX && py >= loY && py <= hiY;
            if (ok) {
                seg.points.push_back(PerspectivePoint{.x = px, .y = py});
            } else if (seg.points.size() >= 2) {
                out.push_back(std::move(seg));
                seg = {};
            } else {
                seg.points.clear();
            }
        }
        if (seg.points.size() >= 2) {
            out.push_back(std::move(seg));
        }
        return;
    }
    const PerspectiveAxis& axis = rig.axes[axisIndex];
    if (axis.finite) {
        // Clip the segment [slightly past cursor -> VP] to [minX, maxX] x [minY, maxY] (Liang-Barsky).
        const double dx = axis.vpX - knotX;
        const double dy = axis.vpY - knotY;
        const double dist = std::hypot(dx, dy);
        const double viewDiag = std::hypot(maxX - minX, maxY - minY);
        double t0 = dist > 1e-6 ? -(0.08 * viewDiag) / dist : 0.0;
        double t1 = 1.0;
        const auto clip = [&](double p, double q) noexcept {
            if (std::abs(p) < 1e-12) {
                return q >= 0.0;
            }
            const double r = q / p;
            if (p < 0.0) {
                if (r > t1) {
                    return false;
                }
                t0 = std::max(t0, r);
            } else {
                if (r < t0) {
                    return false;
                }
                t1 = std::min(t1, r);
            }
            return true;
        };
        if (clip(-dx, knotX - minX) && clip(dx, maxX - knotX) && clip(-dy, knotY - minY) && clip(dy, maxY - knotY)
            && t0 <= t1) {
            PerspectiveGuideSegment seg;
            seg.points = {
                PerspectivePoint{.x = knotX + (t0 * dx), .y = knotY + (t0 * dy)},
                PerspectivePoint{.x = knotX + (t1 * dx), .y = knotY + (t1 * dy)},
            };
            out.push_back(std::move(seg));
        }
        return;
    }
    const PerspectiveAxisTangentResult tan = PerspectiveAxisTangent(rig, axisIndex, knotX, knotY);
    if (!tan.valid) {
        return;
    }
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    if (RulerLineClipToRect(knotX, knotY, knotX + tan.dx, knotY + tan.dy, minX, minY, maxX, maxY, x0, y0, x1, y1)) {
        PerspectiveGuideSegment seg;
        seg.points = {PerspectivePoint{.x = x0, .y = y0}, PerspectivePoint{.x = x1, .y = y1}};
        out.push_back(std::move(seg));
    }
}

void PerspectiveBuildAxialGrid(const PerspectiveRuler& rig, double minX, double minY, double maxX, double maxY,
                               double canvasToDips, std::vector<PerspectiveGridSegment>& out) noexcept {
    out.clear();
    const double density = std::clamp(rig.gridDensity, kPerspectiveGridDensityMin, kPerspectiveGridDensityMax);
    if (density <= 1e-3 || canvasToDips <= 1e-9 || maxX <= minX || maxY <= minY) {
        return;
    }
    const PerspCamera cam = PerspCameraFromRig(rig);
    const PerspVec3 eX = cam.axes[0];
    const PerspVec3 eY = cam.axes[1];
    const PerspVec3 eZ = cam.axes[2];
    const auto worldToCam = [&](double wx, double wy, double wz) noexcept -> PerspVec3 {
        return PerspVec3{
            .x = (wx * eX.x) + (wy * eY.x) + (wz * eZ.x),
            .y = (wx * eX.y) + (wy * eY.y) + (wz * eZ.y),
            .z = (wx * eX.z) + (wy * eY.z) + (wz * eZ.z),
        };
    };
    const auto project3D = [&](PerspVec3 p, double& ox, double& oy) noexcept -> bool {
        const double len = std::hypot(p.x, p.y, p.z);
        if (len <= 1e-6) {
            return false;
        }
        return PerspProjectDir(cam, {p.x / len, p.y / len, p.z / len}, ox, oy);
    };
    const auto clipSegment = [&](double x0, double y0, double x1, double y1, double& cx0, double& cy0, double& cx1,
                                 double& cy1) noexcept -> bool {
        double t0 = 0.0;
        double t1 = 1.0;
        const double dx = x1 - x0;
        const double dy = y1 - y0;
        const auto clip = [&](double p, double q) noexcept -> bool {
            if (std::abs(p) < 1e-12) {
                return q >= 0.0;
            }
            const double r = q / p;
            if (p < 0.0) {
                if (r > t1) {
                    return false;
                }
                t0 = std::max(t0, r);
            } else {
                if (r < t0) {
                    return false;
                }
                t1 = std::min(t1, r);
            }
            return true;
        };
        if (!clip(-dx, x0 - minX) || !clip(dx, maxX - x0) || !clip(-dy, y0 - minY) || !clip(dy, maxY - y0)
            || t0 > t1) {
            return false;
        }
        cx0 = x0 + (t0 * dx);
        cy0 = y0 + (t0 * dy);
        cx1 = x0 + (t1 * dx);
        cy1 = y0 + (t1 * dy);
        return true;
    };

    // Infinite multi-scale dyadic (power-of-2) 3D axial grid targeting constant screen-space density in DIPs.
    // Finer levels smoothly fade in up close / when zoomed in, while coarser levels take over smoothly as
    // foreshortening compresses lines toward the horizon or vanishing points.
    const double targetGapDips = 96.0 / std::max(density, 0.1);
    const double fadeLow = targetGapDips * 0.45;
    const double fadeHigh = targetGapDips * 1.05;
    const int steps = rig.fisheye > 1e-4 ? 28 : 20;

    const auto emitLine = [&](std::uint8_t axis, PerspVec3 origin, PerspVec3 dir, PerspVec3 neighborDir,
                              double neighborStep, double lineExtent) noexcept {
        bool prevValid = false;
        double prevX = 0.0;
        double prevY = 0.0;
        float prevAlpha = 0.0f;
        for (int s = 0; s <= steps; ++s) {
            const double u = ((static_cast<double>(s) / static_cast<double>(steps)) * 2.0) - 1.0;
            const double t = lineExtent * u * std::abs(u);
            const PerspVec3 p{
                .x = origin.x + (t * dir.x),
                .y = origin.y + (t * dir.y),
                .z = origin.z + (t * dir.z),
            };
            double px = 0.0;
            double py = 0.0;
            if (!project3D(p, px, py)) {
                prevValid = false;
                continue;
            }
            // Measure local foreshortened screen-space gap to the adjacent grid line of this dyadic level.
            double nx = 0.0;
            double ny = 0.0;
            bool nOk = project3D({p.x + (neighborStep * neighborDir.x), p.y + (neighborStep * neighborDir.y),
                                  p.z + (neighborStep * neighborDir.z)},
                                 nx, ny);
            if (!nOk) {
                nOk = project3D({p.x - (neighborStep * neighborDir.x), p.y - (neighborStep * neighborDir.y),
                                 p.z - (neighborStep * neighborDir.z)},
                                nx, ny);
            }
            float curAlpha = 0.0f;
            if (nOk) {
                const double gapDips = std::hypot(nx - px, ny - py) * canvasToDips;
                const double tf = std::clamp((gapDips - fadeLow) / (fadeHigh - fadeLow), 0.0, 1.0);
                curAlpha = static_cast<float>(tf * tf * (3.0 - (2.0 * tf)));
            }
            if (prevValid) {
                const float segAlpha = 0.5f * (prevAlpha + curAlpha);
                if (segAlpha >= 0.02f) {
                    double cx0 = 0.0;
                    double cy0 = 0.0;
                    double cx1 = 0.0;
                    double cy1 = 0.0;
                    if (clipSegment(prevX, prevY, px, py, cx0, cy0, cx1, cy1)) {
                        out.push_back(PerspectiveGridSegment{
                            .x0 = cx0,
                            .y0 = cy0,
                            .x1 = cx1,
                            .y1 = cy1,
                            .opacity = segAlpha,
                            .axis = axis,
                        });
                    }
                }
            }
            prevValid = true;
            prevX = px;
            prevY = py;
            prevAlpha = curAlpha;
        }
    };

    constexpr double kRefHeight = 1.0;
    constexpr int kLevelMin = -4;
    constexpr int kLevelMax = 6;
    constexpr int kHalfOddSpan = 15; // odd integers -15..+15 per level (each coarser level doubles world reach)
    const bool enableX = rig.axes[0].enabled;
    const bool enableY = rig.axes[1].enabled;
    const bool enableZ = rig.axes[2].enabled;
    const bool showSideWalls = rig.mode != PerspectiveMode::OnePoint;
    const double focalScale = cam.f * (1.0 + cam.k) * canvasToDips;

    for (int level = kLevelMin; level <= kLevelMax; ++level) {
        const double step = std::ldexp(1.0, level);
        // Skip fine levels whose maximum possible screen-space gap at unit distance is already below fade-in.
        if (step * focalScale < fadeLow * 0.25) {
            continue;
        }
        const double lineExtent = std::max(16.0 * step, 12.0);
        const bool coarsest = level == kLevelMax;
        for (int k = -kHalfOddSpan; k <= kHalfOddSpan; ++k) {
            // Only emit odd multiples at each level so every world coordinate belongs to a unique dyadic level
            // (plus k = 0 once at the coarsest level).
            if (k == 0 && !coarsest) {
                continue;
            }
            if (k != 0 && (k & 1) == 0) {
                continue;
            }
            const double coord = static_cast<double>(k) * step;
            // Quick foreshortening cull: closest point on this line is at least `hypot(kRefHeight, coord)` away.
            const double minDist = std::hypot(kRefHeight, coord);
            if ((step / minDist) * focalScale < fadeLow * 0.25) {
                continue;
            }
            if (enableX) {
                emitLine(0, worldToCam(0.0, kRefHeight, coord), eX, eZ, step, lineExtent);
                emitLine(0, worldToCam(0.0, -kRefHeight, coord), eX, eZ, step, lineExtent);
            }
            if (enableZ) {
                emitLine(2, worldToCam(coord, kRefHeight, 0.0), eZ, eX, step, lineExtent);
                emitLine(2, worldToCam(coord, -kRefHeight, 0.0), eZ, eX, step, lineExtent);
            }
            if (enableY) {
                emitLine(1, worldToCam(coord, 0.0, kRefHeight), eY, eX, step, lineExtent);
                emitLine(1, worldToCam(coord, 0.0, -kRefHeight), eY, eX, step, lineExtent);
                if (showSideWalls) {
                    emitLine(1, worldToCam(kRefHeight, 0.0, coord), eY, eZ, step, lineExtent);
                    emitLine(1, worldToCam(-kRefHeight, 0.0, coord), eY, eZ, step, lineExtent);
                }
            }
        }
    }
}

void PerspectiveCollectVps(const PerspectiveRuler& rig, std::uint8_t axisIndex,
                           std::vector<PerspectivePoint>& out) noexcept {
    out.clear();
    if (axisIndex >= kPerspectiveAxesMax || !rig.axes[axisIndex].enabled) {
        return;
    }
    if (rig.fisheye > 1e-4) {
        const PerspCamera cam = PerspCameraFromRig(rig);
        const PerspVec3 ea = cam.axes[axisIndex];
        for (const double sign : {1.0, -1.0}) {
            double vx = 0.0;
            double vy = 0.0;
            if (PerspProjectDir(cam, {ea.x * sign, ea.y * sign, ea.z * sign}, vx, vy)) {
                out.push_back(PerspectivePoint{.x = vx, .y = vy});
            }
        }
        return;
    }
    const PerspectiveAxis& axis = rig.axes[axisIndex];
    if (axis.finite) {
        out.push_back(PerspectivePoint{.x = axis.vpX, .y = axis.vpY});
    }
}

void PerspectiveCycleAxis(PerspectiveRuler& rig, int delta) noexcept {
    // Order: 0 (Auto), then each enabled axis (1..3).
    std::array<std::uint8_t, kPerspectiveAxesMax + 1> options{};
    std::size_t count = 0;
    options[count++] = 0;
    for (std::uint8_t i = 0; i < kPerspectiveAxesMax; ++i) {
        if (rig.axes[i].enabled) {
            options[count++] = static_cast<std::uint8_t>(i + 1);
        }
    }
    if (count <= 1) {
        rig.selectedAxis = 0;
        return;
    }
    std::size_t currentIdx = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (options[i] == rig.selectedAxis) {
            currentIdx = i;
            break;
        }
    }
    const int step = delta >= 0 ? 1 : -1;
    const auto nextIdx =
        static_cast<std::size_t>((static_cast<int>(currentIdx) + step + static_cast<int>(count)) % static_cast<int>(count));
    rig.selectedAxis = options[nextIdx];
}

PerspectivePlaneFrame PerspectivePlaneBuild(const PerspectiveRuler& rig, PerspectivePlane plane, double anchorX,
                                            double anchorY) noexcept {
    PerspectivePlaneFrame frame{};
    if (plane == PerspectivePlane::None || plane >= PerspectivePlane::Count_) {
        return frame;
    }
    const double f = PerspectiveFocalLength(rig);
    const double rollRad = rig.rollDegrees * (std::numbers::pi / 180.0);
    const double cosR = std::cos(rollRad);
    const double sinR = std::sin(rollRad);

    double principalU = 0.0;
    double principalV = 0.0;
    double pitchRad = 0.0;
    double yawRad = 0.0;
    if (rig.mode == PerspectiveMode::OnePoint) {
        principalV = rig.horizonOffset * rig.refSize;
        principalU = std::tan(std::clamp(rig.yawDegrees * (std::numbers::pi / 180.0), -1.2, 1.2)) * f * 0.5;
    } else if (rig.mode == PerspectiveMode::TwoPoint) {
        principalV = rig.horizonOffset * rig.refSize;
        yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
    } else {
        pitchRad = rig.pitchDegrees * (std::numbers::pi / 180.0);
        yawRad = rig.yawDegrees * (std::numbers::pi / 180.0);
    }

    // World basis vectors in camera space (+X right, +Y down, +Z forward), matching PerspectiveRigRebuild.
    const double cY = std::cos(yawRad);
    const double sY = std::sin(yawRad);
    const double cP = std::cos(pitchRad);
    const double sP = std::sin(pitchRad);

    struct Vec3 {
        double x;
        double y;
        double z;
    };
    Vec3 ex{};
    Vec3 ey{};
    Vec3 ez{};
    if (rig.mode == PerspectiveMode::OnePoint) {
        ex = {1.0, 0.0, 0.0};
        ey = {0.0, 1.0, 0.0};
        ez = {0.0, 0.0, 1.0};
    } else {
        ex = {-cY, -sY * sP, sY * cP};
        ey = {0.0, cP, sP};
        ez = {sY, -cY * sP, cY * cP};
    }

    Vec3 uAxis{};
    Vec3 vAxis{};
    switch (plane) {
        case PerspectivePlane::XY:
            uAxis = ex;
            vAxis = ey;
            break;
        case PerspectivePlane::XZ:
            uAxis = ex;
            vAxis = ez;
            break;
        case PerspectivePlane::YZ:
            uAxis = ez;
            vAxis = ey;
            break;
        case PerspectivePlane::None:
        case PerspectivePlane::Count_:
            return frame;
    }

    // Unproject anchor into camera space at Z = f (1 world unit == 1 canvas pixel at the anchor).
    const double dx = anchorX - rig.centerX;
    const double dy = anchorY - rig.centerY;
    const double localU = (dx * cosR) + (dy * sinR);
    const double localV = (-dx * sinR) + (dy * cosR);

    frame.centerX = rig.centerX;
    frame.centerY = rig.centerY;
    frame.principalU = principalU;
    frame.principalV = principalV;
    frame.focalLength = f;
    frame.cosRoll = cosR;
    frame.sinRoll = sinR;
    frame.fisheye = std::clamp(rig.fisheye, kPerspectiveFisheyeMin, kPerspectiveFisheyeMax);
    if (frame.fisheye > 1e-4) {
        const PerspCamera cam = PerspCameraFromRig(rig);
        const PerspVec3 anchorRay = PerspUnprojectPoint(cam, anchorX, anchorY);
        frame.origX = anchorRay.x * f;
        frame.origY = anchorRay.y * f;
        frame.origZ = anchorRay.z * f;
    } else {
        frame.origX = localU - principalU;
        frame.origY = localV - principalV;
        frame.origZ = f;
    }
    frame.ux = uAxis.x;
    frame.uy = uAxis.y;
    frame.uz = uAxis.z;
    frame.vx = vAxis.x;
    frame.vy = vAxis.y;
    frame.vz = vAxis.z;
    frame.plane = plane;

    // Orient U to point roughly right on canvas and V roughly down, so transform handles never feel mirrored/inverted.
    double ox = 0.0;
    double oy = 0.0;
    double px = 0.0;
    double py = 0.0;
    if (PerspectivePlaneProject(frame, 0.0, 0.0, ox, oy)) {
        if (PerspectivePlaneProject(frame, 1.0, 0.0, px, py) && (px - ox) < 0.0) {
            frame.ux = -frame.ux;
            frame.uy = -frame.uy;
            frame.uz = -frame.uz;
        }
        if (PerspectivePlaneProject(frame, 0.0, 1.0, px, py) && (py - oy) < 0.0) {
            frame.vx = -frame.vx;
            frame.vy = -frame.vy;
            frame.vz = -frame.vz;
        }
    }

    // Normal = U x V.
    frame.nx = (frame.uy * frame.vz) - (frame.uz * frame.vy);
    frame.ny = (frame.uz * frame.vx) - (frame.ux * frame.vz);
    frame.nz = (frame.ux * frame.vy) - (frame.uy * frame.vx);
    const double nLen = std::hypot(frame.nx, frame.ny, frame.nz);
    if (nLen <= kRulerEpsilon) {
        return frame;
    }
    frame.nx /= nLen;
    frame.ny /= nLen;
    frame.nz /= nLen;

    // If the anchor sits nearly edge-on to the plane (e.g. XZ floor right on the horizon), nudge slightly off the
    // horizon along the normal so the plane remains non-degenerate and liftable.
    const double planeDist = (frame.origX * frame.nx) + (frame.origY * frame.ny) + (frame.origZ * frame.nz);
    const double minDist = f * 0.12;
    if (std::abs(planeDist) < minDist) {
        const double sign = planeDist >= 0.0 ? 1.0 : -1.0;
        const double shift = (sign * minDist) - planeDist;
        frame.origX += frame.nx * shift;
        frame.origY += frame.ny * shift;
        frame.origZ += frame.nz * shift;
        if (frame.fisheye <= 1e-4 && frame.origZ < f * 0.2) {
            frame.origZ = f;
        }
    }

    // Compensate for off-axis pinhole corner stretching when the selection sits far from the principal point on an
    // infinite canvas (not needed for conformal stereographic fisheye): rescale U/V basis lengths so their
    // screen-space ratio matches true viewing-ray foreshortening `sin(angle(axis, ray))` while keeping VPs identical.
    const double rayLen = std::hypot(frame.origX, frame.origY, frame.origZ);
    if (frame.fisheye <= 1e-4 && rayLen > kRulerEpsilon && PerspectivePlaneProject(frame, 0.0, 0.0, ox, oy)) {
        const double rx = frame.origX / rayLen;
        const double ry = frame.origY / rayLen;
        const double rz = frame.origZ / rayLen;
        const auto compensate = [&](double& ax, double& ay, double& az, double testP, double testQ) noexcept {
            double tx = 0.0;
            double ty = 0.0;
            if (!PerspectivePlaneProject(frame, testP, testQ, tx, ty)) {
                return;
            }
            const double pinholeLen = std::hypot(tx - ox, ty - oy);
            if (pinholeLen <= 1e-4) {
                return;
            }
            const double dotR = (ax * rx) + (ay * ry) + (az * rz);
            const double trueForeshorten = std::max(std::sqrt(std::max(0.0, 1.0 - (dotR * dotR))), 0.15);
            const double scale = trueForeshorten / pinholeLen;
            ax *= scale;
            ay *= scale;
            az *= scale;
        };
        compensate(frame.ux, frame.uy, frame.uz, 1.0, 0.0);
        compensate(frame.vx, frame.vy, frame.vz, 0.0, 1.0);
    }

    frame.valid = true;
    return frame;
}

bool PerspectivePlaneProject(const PerspectivePlaneFrame& frame, double p, double q, double& outX,
                             double& outY) noexcept {
    const double cx = frame.origX + (p * frame.ux) + (q * frame.vx);
    const double cy = frame.origY + (p * frame.uy) + (q * frame.vy);
    const double cz = frame.origZ + (p * frame.uz) + (q * frame.vz);
    if (frame.fisheye > 1e-4) {
        const double len = std::hypot(cx, cy, cz);
        if (len <= 1e-6) {
            return false;
        }
        const double rx = cx / len;
        const double ry = cy / len;
        const double rz = cz / len;
        const double denom = rz + frame.fisheye;
        if (denom <= 0.04) {
            return false;
        }
        const double s = (frame.focalLength * (1.0 + frame.fisheye)) / denom;
        const double u = frame.principalU + (s * rx);
        const double v = frame.principalV + (s * ry);
        outX = frame.centerX + (u * frame.cosRoll) - (v * frame.sinRoll);
        outY = frame.centerY + (u * frame.sinRoll) + (v * frame.cosRoll);
        return std::isfinite(outX) && std::isfinite(outY);
    }
    if (cz <= frame.focalLength * 0.05) {
        return false;
    }
    const double u = frame.principalU + (frame.focalLength * (cx / cz));
    const double v = frame.principalV + (frame.focalLength * (cy / cz));
    outX = frame.centerX + (u * frame.cosRoll) - (v * frame.sinRoll);
    outY = frame.centerY + (u * frame.sinRoll) + (v * frame.cosRoll);
    return std::isfinite(outX) && std::isfinite(outY);
}

bool PerspectivePlaneUnproject(const PerspectivePlaneFrame& frame, double canvasX, double canvasY, double& outP,
                               double& outQ) noexcept {
    if (!frame.valid) {
        return false;
    }
    const double dx = canvasX - frame.centerX;
    const double dy = canvasY - frame.centerY;
    const double localU = (dx * frame.cosRoll) + (dy * frame.sinRoll);
    const double localV = (-dx * frame.sinRoll) + (dy * frame.cosRoll);
    double rx = 0.0;
    double ry = 0.0;
    double rz = 1.0;
    double minT = frame.focalLength * 0.05;
    if (frame.fisheye > 1e-4) {
        const double invScale = 1.0 / (frame.focalLength * (1.0 + frame.fisheye));
        const double x = (localU - frame.principalU) * invScale;
        const double y = (localV - frame.principalV) * invScale;
        const double r2 = (x * x) + (y * y);
        const double disc = std::max(0.0, 1.0 + ((1.0 - (frame.fisheye * frame.fisheye)) * r2));
        rz = (-(frame.fisheye * r2) + std::sqrt(disc)) / (1.0 + r2);
        const double factor = rz + frame.fisheye;
        rx = x * factor;
        ry = y * factor;
        minT = frame.focalLength * 0.02;
    } else {
        rx = (localU - frame.principalU) / frame.focalLength;
        ry = (localV - frame.principalV) / frame.focalLength;
        rz = 1.0;
    }

    const double denom = (rx * frame.nx) + (ry * frame.ny) + (rz * frame.nz);
    if (std::abs(denom) <= 1e-6) {
        return false;
    }
    const double numer = (frame.origX * frame.nx) + (frame.origY * frame.ny) + (frame.origZ * frame.nz);
    const double t = numer / denom;
    if (!std::isfinite(t) || t <= minT) {
        return false;
    }
    const double hx = (rx * t) - frame.origX;
    const double hy = (ry * t) - frame.origY;
    const double hz = (rz * t) - frame.origZ;
    const double uLenSq = (frame.ux * frame.ux) + (frame.uy * frame.uy) + (frame.uz * frame.uz);
    const double vLenSq = (frame.vx * frame.vx) + (frame.vy * frame.vy) + (frame.vz * frame.vz);
    if (uLenSq <= kRulerEpsilon || vLenSq <= kRulerEpsilon) {
        return false;
    }
    outP = ((hx * frame.ux) + (hy * frame.uy) + (hz * frame.uz)) / uLenSq;
    outQ = ((hx * frame.vx) + (hy * frame.vy) + (hz * frame.vz)) / vLenSq;
    return std::isfinite(outP) && std::isfinite(outQ);
}

} // namespace Midori
