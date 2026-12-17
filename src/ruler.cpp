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

struct RadialSymmetryFilePayload {
    double cx;
    double cy;
    double angle;
    std::uint32_t count;
    std::uint32_t reserved;
};
static_assert(std::is_trivially_copyable_v<RadialSymmetryFilePayload>);
static_assert(sizeof(RadialSymmetryFilePayload) == 32);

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
                total += sizeof(RulerFileHeader) + sizeof(LineRulerFilePayload);
                break;
            case RulerKind::SymmetryRadial:
                total += sizeof(RulerFileHeader) + sizeof(RadialSymmetryFilePayload);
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
                    .payloadBytes = sizeof(LineRulerFilePayload),
                };
                const LineRulerFilePayload payload{
                    .ax = ruler.line.ax,
                    .ay = ruler.line.ay,
                    .bx = ruler.line.bx,
                    .by = ruler.line.by,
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
                    .payloadBytes = sizeof(RadialSymmetryFilePayload),
                };
                const RadialSymmetryFilePayload payload{
                    .cx = ruler.radial.cx,
                    .cy = ruler.radial.cy,
                    .angle = ruler.radial.angle,
                    .count = std::clamp(ruler.radial.count, kRadialSymmetryMin, kRadialSymmetryMax),
                    .reserved = 0,
                };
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
            if (header.payloadBytes != sizeof(LineRulerFilePayload)) {
                return false;
            }
            LineRulerFilePayload payload{};
            std::memcpy(&payload, data.data() + offset, sizeof(payload));
            offset += sizeof(payload);
            const LineRuler line{.ax = payload.ax, .ay = payload.ay, .bx = payload.bx, .by = payload.by};
            if (!LineValid(line)) {
                return false;
            }
            const auto kind = static_cast<RulerKind>(header.kind);
            parsed.push_back(Ruler{
                .line = line,
                .radial = {},
                .id = nextId++,
                .kind = kind,
                .enabled = enabled,
                .selected = RulerIsSymmetry(kind) ? enabled : false,
            });
        } else if (header.kind == std::to_underlying(RulerKind::SymmetryRadial)) {
            if (header.payloadBytes != sizeof(RadialSymmetryFilePayload)) {
                return false;
            }
            RadialSymmetryFilePayload payload{};
            std::memcpy(&payload, data.data() + offset, sizeof(payload));
            offset += sizeof(payload);
            const RadialSymmetry radial{
                .cx = payload.cx, .cy = payload.cy, .angle = payload.angle, .count = payload.count};
            if (!RadialValid(radial)) {
                return false;
            }
            parsed.push_back(Ruler{
                .line = {},
                .radial = radial,
                .id = nextId++,
                .kind = RulerKind::SymmetryRadial,
                .enabled = enabled,
                .selected = enabled,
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

} // namespace Midori
