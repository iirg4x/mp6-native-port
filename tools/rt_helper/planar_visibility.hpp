// A large visible triangle suggests a plane on which it may pay to skip rays.
// The triangle index is only a hint. Every accepted view projects its current
// casters onto the current plane before the ray shader can use an empty cell.
struct PlanarGridParameters {
    float x[4];
    float y[4];
    float up[4];
    float scale[4];
    uint32_t enabled[4];
    float aoConfig[4];     // Height cutoff, top, biased origin minimum, radius.
    float shadowConfig[4]; // Height cutoff, top, origin minimum.
    float cone[4];         // Center slopes, then maximum deviation from those slopes.
    uint32_t ranges[4][4]; // End offsets with the eight-bit instance mask in the high byte.
};
static_assert(sizeof(PlanarGridParameters) == 192);

constexpr float kGpuPlanarGuard = 0.04f;
constexpr float kGpuPlanarSlab = 0.12f;
constexpr float kGpuPlanarNormalDot = 0.98f;
constexpr float kGpuPlanarCoordinateLimit = 8192.f;

using GpuPlanarVec = std::array<double, 3>;
using GpuPlanarPoint = std::array<double, 2>;

GpuPlanarVec gpu_planar_vector(const float vertex[3]) { return {vertex[0], vertex[1], vertex[2]}; }

double gpu_planar_dot(const GpuPlanarVec& a, const GpuPlanarVec& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

GpuPlanarVec gpu_planar_cross(const GpuPlanarVec& a, const GpuPlanarVec& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

GpuPlanarVec gpu_planar_unit(GpuPlanarVec a) {
    const double squared = gpu_planar_dot(a, a);
    if (!(squared > 1.e-12) || !std::isfinite(squared)) return {};
    const double inv = 1.0 / std::sqrt(squared);
    for (auto& v : a)
        v *= inv;
    return a;
}

GpuPlanarPoint gpu_planar_project(const float vertex[3], const ShaderParameters& p) {
    GpuPlanarPoint screen{};
    for (unsigned axis = 0; axis < 2; ++axis) {
        const double ndc =
            (vertex[axis] / -double(vertex[2]) - p.inverseProjection[axis][3]) / p.inverseProjection[axis][axis];
        const double pixel = p.viewport[axis] + p.viewport[2 + axis] * (0.5 + 0.5 * (axis ? -ndc : ndc));
        screen[axis] = std::clamp(pixel, double(p.rect[axis]), double(p.rect[2 + axis]));
    }
    return screen;
}

double gpu_planar_candidate_area(const mp6rt_triangle& t, const ShaderParameters& p) {
    for (const auto& v : t.position) {
        if (!(v[2] < -1 && std::abs(v[2]) <= kGpuPlanarCoordinateLimit &&
              std::abs(v[0]) <= kGpuPlanarCoordinateLimit && std::abs(v[1]) <= kGpuPlanarCoordinateLimit))
            return 0;
    }
    const auto a = gpu_planar_project(t.position[0], p);
    const auto b = gpu_planar_project(t.position[1], p);
    const auto c = gpu_planar_project(t.position[2], p);
    return std::abs((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]));
}

bool gpu_planar_candidate_role(const mp6rt_evaluate_desc& desc, uint32_t triangle) {
    const uint32_t role = desc.triangleGroups ? desc.triangleGroups[triangle] : 0;
    return (kInstanceMasks[role ? role + 1 : kWorldMoving] & 1) != 0;
}

struct GpuPlanarCandidate {
    GpuPlanarVec normal{};
    double height = 0;
    double area = 0;
    uint32_t index = UINT32_MAX;

    void test(const mp6rt_evaluate_desc& desc, const ShaderParameters& p, uint32_t i, double perspectiveScale) {
        if (!gpu_planar_candidate_role(desc, i)) return;
        const auto& t = desc.triangles[i];
        const auto a = gpu_planar_vector(t.position[0]);
        const GpuPlanarVec ab{double(t.position[1][0]) - a[0], double(t.position[1][1]) - a[1],
                              double(t.position[1][2]) - a[2]};
        const GpuPlanarVec ac{double(t.position[2][0]) - a[0], double(t.position[2][1]) - a[1],
                              double(t.position[2][2]) - a[2]};
        const auto cross = gpu_planar_cross(ab, ac);
        const double z = std::abs(cross[2]);
        if (!(z > 1.0 && cross[1] * cross[2] >= 0.08 * z * z)) return;
        if (!(a[2] < -1 && t.position[1][2] < -1 && t.position[2][2] < -1)) return;
        // The perspective area from the scalar triple product is cheap to
        // screen. Only viable candidates need six perspective divides.
        const double divisor = -a[2] * t.position[1][2] * t.position[2][2];
        if (!(std::abs(gpu_planar_dot(a, cross)) * perspectiveScale > area * divisor)) return;
        const double score = gpu_planar_candidate_area(t, p);
        if (!(score > area)) return;
        auto up = gpu_planar_unit(cross);
        if (up[2] < 0) {
            for (double& axis : up)
                axis = -axis;
        }
        const double summit = gpu_planar_dot(up, a);
        if (up[2] < 0.65 || up[1] < 0.08 || !(summit < -1)) return;
        normal = up;
        height = summit;
        area = score;
        index = i;
    }
};

PlanarGridParameters plan_visibility_grid(const mp6rt_evaluate_desc& desc, const ShaderParameters& p,
                                          uint32_t& hint) {
    PlanarGridParameters result{};
    const double pixels = double(p.rect[2] - p.rect[0]) * double(p.rect[3] - p.rect[1]);
    if (p.focusCasterId || pixels < kFastTraceMinPixels || desc.triangleCount > 32768 ||
        !(p.effects & (MP6RT_EFFECT_SOFT_SHADOWS | MP6RT_EFFECT_AO)))
        return result;
    for (unsigned axis = 0; axis < 2; ++axis) {
        if (!(p.inverseProjection[axis][axis] > 0 && p.viewport[axis + 2] > 0 &&
              std::isfinite(p.inverseProjection[axis][axis]) && std::isfinite(p.inverseProjection[axis][3]) &&
              std::isfinite(p.viewport[axis]) && std::isfinite(p.viewport[axis + 2])))
            return result;
    }
    GpuPlanarCandidate candidate;
    candidate.area = pixels * 0.004;
    const double perspectiveScale = 0.25 * double(p.viewport[2]) * p.viewport[3] /
                                    (double(p.inverseProjection[0][0]) * p.inverseProjection[1][1]);
    if (hint < desc.triangleCount) candidate.test(desc, p, hint, perspectiveScale);
    const uint32_t stride = std::max(1u, (desc.triangleCount + 1023) / 1024);
    if (candidate.area < pixels * 0.08) {
        for (uint32_t i = 0; i < desc.triangleCount; ++i)
            candidate.test(desc, p, i, perspectiveScale);
    }
    if (candidate.index == UINT32_MAX) return {};
    if (candidate.area < pixels * 0.08) {
        double support = 0;
        for (uint32_t i = stride / 2; i < desc.triangleCount; i += stride) {
            if (!gpu_planar_candidate_role(desc, i)) continue;
            const auto& t = desc.triangles[i];
            bool samePlane = true;
            for (const auto& v : t.position) {
                samePlane &=
                    std::abs(gpu_planar_dot(candidate.normal, gpu_planar_vector(v)) - candidate.height) < 0.06;
            }
            if (samePlane) support += gpu_planar_candidate_area(t, p);
        }
        if (support * stride < pixels * 0.5) return {};
    }
    hint = candidate.index;
    const auto x0 = gpu_planar_unit(gpu_planar_cross(candidate.normal, {0, 1, 0}));
    const auto y0 = gpu_planar_cross(candidate.normal, x0);
    for (unsigned i = 0; i < 3; ++i) {
        result.x[i] = float(x0[i]);
        result.y[i] = float(y0[i]);
        result.up[i] = float(candidate.normal[i]);
    }
    result.up[3] = float(candidate.height);
    result.scale[2] = kGpuPlanarSlab;
    const auto x = gpu_planar_vector(result.x), y = gpu_planar_vector(result.y),
               up = gpu_planar_vector(result.up);
    const double height = result.up[3];

    // Grid extent only limits where the shader can use the certificate.
    GpuPlanarPoint low{HUGE_VAL, HUGE_VAL}, high{-HUGE_VAL, -HUGE_VAL};
    for (unsigned i = 0; i < 4; ++i) {
        GpuPlanarVec ray{0, 0, -1};
        for (unsigned axis = 0; axis < 2; ++axis) {
            const double pixel = p.rect[(i & (1u << axis)) ? 2 + axis : axis];
            const double ndc = (2 * (pixel - p.viewport[axis]) / p.viewport[axis + 2] - 1) * (axis ? -1 : 1);
            ray[axis] = ndc * p.inverseProjection[axis][axis] + p.inverseProjection[axis][3];
        }
        const double rise = gpu_planar_dot(up, ray);
        if (!(rise < -0.1)) return {};
        const double distance = height / rise;
        const GpuPlanarPoint uv{gpu_planar_dot(x, ray) * distance, gpu_planar_dot(y, ray) * distance};
        for (unsigned axis = 0; axis < 2; ++axis) {
            low[axis] = std::min(low[axis], uv[axis]);
            high[axis] = std::max(high[axis], uv[axis]);
        }
    }
    for (unsigned axis = 0; axis < 2; ++axis) {
        const double extent = high[axis] - low[axis] + 2;
        if (!(extent > 1 && extent <= 32768 && std::abs(low[axis]) <= 32768)) return {};
        (axis ? result.y : result.x)[3] = float(low[axis] - 1);
        result.scale[axis] = float(64 / extent);
    }
    const double minOrigin = height - kGpuPlanarSlab - kGpuPlanarGuard;
    const double maxOrigin = height + kGpuPlanarSlab + kGpuPlanarGuard;
    if ((p.effects & MP6RT_EFFECT_AO) && p.aoBias >= 0 && p.aoBias <= 16 && p.aoRadius > p.aoBias &&
        p.aoRadius <= 128) {
        result.enabled[0] = 1;
        result.aoConfig[2] =
            std::nextafter(float(minOrigin + kGpuPlanarNormalDot * p.aoBias - kGpuPlanarGuard), -HUGE_VALF);
        result.aoConfig[0] = std::nextafter(result.aoConfig[2] - kGpuPlanarGuard, -HUGE_VALF);
        result.aoConfig[1] =
            std::nextafter(float(maxOrigin + p.aoBias + 1.001 * p.aoRadius + 2 * kGpuPlanarGuard), HUGE_VALF);
        result.aoConfig[3] = p.aoRadius;
    }
    if (!(p.effects & MP6RT_EFFECT_SOFT_SHADOWS) || !(p.rayBias >= 0 && p.rayBias <= 16) ||
        !(p.maxDistance > p.rayBias && p.maxDistance <= 65536))
        return result;
    GpuPlanarVec selected{};
    // Bound the change of any unit-vector component over the 2.5-degree
    // directional emitter. Its chord is 0.04363, rounded outward here to
    // include normalization and sample-frame error.
    constexpr double cap = 0.046;
    for (uint32_t i = 0; i < p.lightCount; ++i) {
        const auto& light = p.lights[i].light;
        if (light.isPoint || light.slot >= 8) continue;
        const auto raw = gpu_planar_vector(light.positionOrDirection);
        const double length = gpu_planar_dot(raw, raw);
        if (!(length > 0.0001 && length < 1.e12)) continue;
        const auto direction = gpu_planar_unit(raw);
        const double dz = gpu_planar_dot(up, direction);
        if (direction[2] < -0.98 || dz < 0.60) continue;
        if (result.enabled[1] && direction != selected) continue;
        result.enabled[1] |= 1u << light.slot;
        if (direction == selected) continue;
        selected = direction;
        result.shadowConfig[0] =
            std::nextafter(float(minOrigin + p.rayBias * (dz - cap) - kGpuPlanarGuard), -HUGE_VALF);
        result.shadowConfig[1] =
            std::nextafter(float(maxOrigin + 1.001 * p.maxDistance + kGpuPlanarGuard), HUGE_VALF);
        result.shadowConfig[2] = std::nextafter(float(minOrigin), -HUGE_VALF);
        const GpuPlanarPoint d{gpu_planar_dot(x, direction), gpu_planar_dot(y, direction)};
        for (unsigned axis = 0; axis < 2; ++axis) {
            result.cone[axis] = float(d[axis] / dz);
            double slopeError = 0;
            for (double axisError : {-cap, cap}) {
                for (double riseError : {-cap, cap}) {
                    const double slope = (d[axis] + axisError) / (dz + riseError);
                    slopeError = std::max(slopeError, std::abs(slope - result.cone[axis]));
                }
            }
            result.cone[2 + axis] = std::nextafter(float(slopeError), HUGE_VALF);
        }
    }
    for (uint32_t i = 0; i < p.lightCount; ++i) {
        const auto& light = p.lights[i].light;
        if (light.slot >= 8 || !(result.enabled[1] & (1u << light.slot))) continue;
        if (light.isPoint || gpu_planar_unit(gpu_planar_vector(light.positionOrDirection)) != selected)
            result.enabled[1] &= ~(1u << light.slot);
    }
    return result;
}
