#pragma once

// One ray tracing scene for every camera of a frame.
//
// Each camera of a split-screen frame captures the world it draws in its own
// view space, so four cameras over one world hand over four copies of it and
// four acceleration structures are updated. Here the cameras' captures are
// merged: the first camera's view space becomes the scene's, an object the
// other cameras also drew is kept once, and what only some cameras drew (a
// player's own character) is tagged with its owners so the other cameras'
// rays pass through it. One structure is built; the other cameras only trace.
//
// Nothing here knows the game's cameras. Where a later camera stands is found
// from the geometry itself: the rigid motion that takes its copy of the shared
// objects onto the first camera's. An object that does not land there (posed
// differently for that camera) simply stays that camera's own.

#include <aurora/raytracing.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "mp6_rt_scene.h"

namespace mp6::rt::shared {
namespace native = aurora::gfx::raytracing;

struct Scene {
    std::vector<native::ShadowTriangle> triangles;
    std::vector<native::Receiver> receivers;
    std::vector<native::MaskedTriangle> masks;
    std::vector<uint8_t> groups;
    std::vector<native::OpacityMask> opacityMasks;
    std::vector<uint8_t> opacityTexels;
    std::vector<native::DiffuseBlock> diffuseBlocks;
    bool traced = false; // a job of the frame has built the structure
};

// One camera's job: its capture, its description (in its own view space on
// entry, rewritten on success) and the lights the description points to.
struct Camera {
    const Mp6RtSceneSnapshot *scene;
    native::RayDesc *desc;
    native::ShadowLight *lights;
};

namespace detail {
struct Rigid {
    double r[3][3];
    double t[3];
};

inline void apply(const Rigid &m, const float in[3], double out[3]) {
    for (int row = 0; row < 3; ++row)
        out[row] = m.r[row][0] * in[0] + m.r[row][1] * in[1] + m.r[row][2] * in[2] + m.t[row];
}

inline void rotate(const Rigid &m, const float in[3], float out[3]) {
    const double x = in[0], y = in[1], z = in[2];
    for (int row = 0; row < 3; ++row) out[row] = float(m.r[row][0] * x + m.r[row][1] * y + m.r[row][2] * z);
}

struct Pair {
    const float *from; // a vertex in the camera's view space
    const float *to;   // the same vertex in the scene's
};

// Horn's closed form: the rotation is the dominant eigenvector of a 4x4
// matrix built from the point covariances, found here by power iteration.
inline bool fit(const std::vector<Pair> &pairs, const std::vector<uint8_t> &use, Rigid &out) {
    double ca[3]{}, cb[3]{};
    size_t count = 0;
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (!use[i]) continue;
        for (int a = 0; a < 3; ++a) {
            ca[a] += pairs[i].from[a];
            cb[a] += pairs[i].to[a];
        }
        ++count;
    }
    if (count < 4) return false;
    for (int a = 0; a < 3; ++a) {
        ca[a] /= double(count);
        cb[a] /= double(count);
    }
    double s[3][3]{};
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (!use[i]) continue;
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b)
                s[a][b] += (pairs[i].from[a] - ca[a]) * (pairs[i].to[b] - cb[b]);
    }
    double n[4][4] = {
        {s[0][0] + s[1][1] + s[2][2], s[1][2] - s[2][1], s[2][0] - s[0][2], s[0][1] - s[1][0]},
        {s[1][2] - s[2][1], s[0][0] - s[1][1] - s[2][2], s[0][1] + s[1][0], s[2][0] + s[0][2]},
        {s[2][0] - s[0][2], s[0][1] + s[1][0], -s[0][0] + s[1][1] - s[2][2], s[1][2] + s[2][1]},
        {s[0][1] - s[1][0], s[2][0] + s[0][2], s[1][2] + s[2][1], -s[0][0] - s[1][1] + s[2][2]},
    };
    // Shift the spectrum so the wanted eigenvalue is the largest in magnitude.
    double shift = 0;
    for (auto &row : n)
        for (double value : row) shift += std::abs(value);
    if (!(shift > 0) || !std::isfinite(shift)) return false;
    for (int i = 0; i < 4; ++i) n[i][i] += shift;
    double q[4] = {1, 0, 0, 0};
    for (int iteration = 0; iteration < 256; ++iteration) {
        double next[4]{};
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) next[i] += n[i][j] * q[j];
        const double length = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2] + next[3] * next[3]);
        if (!(length > 0)) return false;
        double change = 0;
        for (int i = 0; i < 4; ++i) {
            next[i] /= length;
            change += std::abs(next[i] - q[i]);
            q[i] = next[i];
        }
        if (change < 1e-15) break;
    }
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const double rotation[3][3] = {
        {w * w + x * x - y * y - z * z, 2 * (x * y - w * z), 2 * (x * z + w * y)},
        {2 * (x * y + w * z), w * w - x * x + y * y - z * z, 2 * (y * z - w * x)},
        {2 * (x * z - w * y), 2 * (y * z + w * x), w * w - x * x - y * y + z * z},
    };
    for (int a = 0; a < 3; ++a) {
        for (int b = 0; b < 3; ++b) out.r[a][b] = rotation[a][b];
        out.t[a] = cb[a] - (rotation[a][0] * ca[0] + rotation[a][1] * ca[1] + rotation[a][2] * ca[2]);
    }
    return true;
}

inline double miss(const Rigid &m, const float from[3], const float to[3]) {
    double moved[3];
    apply(m, from, moved);
    const double dx = moved[0] - to[0], dy = moved[1] - to[1], dz = moved[2] - to[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// The shader's receiver query allows 0.35 units at the least, and view-space
// floats here resolve a few thousandths.
constexpr double kMatchTolerance = 0.05;
constexpr size_t kMaxTriangles = 1048576; // the helper's MP6RT_MAX_TRIANGLES

inline uint64_t caster_key(const Mp6RtCaster &caster) {
    uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    mix(uint64_t(uint32_t(caster.model)));
    mix(caster.generation);
    mix(uint64_t(uint32_t(caster.material)));
    mix(caster.triangle_count);
    mix(caster.flags);
    mix(caster.authored_opacity);
    return hash;
}

inline bool same_caster(const Mp6RtCaster &a, const Mp6RtCaster &b) {
    return a.model == b.model && a.generation == b.generation && a.material == b.material &&
           a.triangle_count == b.triangle_count && a.flags == b.flags &&
           a.authored_opacity == b.authored_opacity;
}

inline bool valid_range(const Mp6RtCaster &caster, size_t triangles) {
    return caster.triangle_count && caster.first_triangle <= triangles &&
           caster.triangle_count <= triangles - caster.first_triangle;
}

// A caster's three probes: corners of its first, middle and last triangle.
inline void probes(const Mp6RtCaster &caster, size_t out[3][2]) {
    out[0][0] = caster.first_triangle;
    out[0][1] = 0;
    out[1][0] = caster.first_triangle + caster.triangle_count / 2;
    out[1][1] = 1;
    out[2][0] = caster.first_triangle + caster.triangle_count - 1;
    out[2][1] = 2;
}

inline bool same_diffuse(const native::RayDesc &a, size_t ta, const native::RayDesc &b, size_t tb) {
    const auto &ra = a.triangleReceivers[ta];
    const auto &rb = b.triangleReceivers[tb];
    if (ra.diffuse != rb.diffuse || ra.pbr != rb.pbr) return false;
    const auto ia = ra.diffuseMap, ib = rb.diffuseMap;
    if (!ia || !ib) return ia == ib;
    if (ia > a.diffuseBlocks.size() || ib > b.diffuseBlocks.size()) return false;
    const auto *ua = a.diffuseBlocks[ia - 1].word;
    const auto *ub = b.diffuseBlocks[ib - 1].word;
    if (std::memcmp(ua, ub, 3 * sizeof(uint32_t)) ||
        ((ua[3] ^ ub[3]) & ~MP6RT_DIFFUSE_DISTANCE_MASK)) return false;
    const uint32_t da = ua[3] & MP6RT_DIFFUSE_DISTANCE_MASK, db = ub[3] & MP6RT_DIFFUSE_DISTANCE_MASK;
    if (!da || !db) return da == db; // Constant texture fallback.
    if (da >= ia || db >= ib || da < MP6RT_DIFFUSE_TILE_BLOCKS || db < MP6RT_DIFFUSE_TILE_BLOCKS)
        return false;
    return !std::memcmp(&a.diffuseBlocks[ia - da - 1], &b.diffuseBlocks[ib - db - 1], sizeof(native::DiffuseBlock));
}

inline bool same_surface(const native::RayDesc &a, size_t ta, const native::RayDesc &b, size_t tb) {
    const uint8_t groupA = a.triangleGroups.empty() ? uint8_t{0} : a.triangleGroups[ta];
    const uint8_t groupB = b.triangleGroups.empty() ? uint8_t{0} : b.triangleGroups[tb];
    if (groupA != groupB) return false;
    const bool maskedA = !a.triangleMasks.empty() && a.triangleMasks[ta].maskIndex != MP6RT_OPAQUE_MASK;
    const bool maskedB = !b.triangleMasks.empty() && b.triangleMasks[tb].maskIndex != MP6RT_OPAQUE_MASK;
    if (maskedA != maskedB) return false;
    const uint32_t opacityA = a.triangleMasks.empty() ? 0u : a.triangleMasks[ta].authoredOpacity;
    const uint32_t opacityB = b.triangleMasks.empty() ? 0u : b.triangleMasks[tb].authoredOpacity;
    if (opacityA != opacityB) return false;
    if (a.triangleReceivers.empty()) return true;
    const auto &ra = a.triangleReceivers[ta];
    const auto &rb = b.triangleReceivers[tb];
    return ra.lightMask == rb.lightMask && ra.attenuation == rb.attenuation &&
           !std::memcmp(ra.ambient, rb.ambient, sizeof(ra.ambient));
}

struct Placement {
    Rigid toScene;
    std::vector<int32_t> match;  // per caster: the first camera's caster, or -1
    std::vector<uint8_t> shared; // per triangle: the first camera's copy stands for it
    // Scratch kept between frames: a merge runs every frame on the render
    // worker, and allocating these each time was a share of its cost.
    std::vector<uint8_t> taken;
    std::vector<Pair> pairs;
    std::vector<uint32_t> pairCaster;
    std::vector<uint8_t> use;
    std::vector<double> error, sorted;
};

// The first camera's casters by caster_key, sorted by key then index.
using CasterIndex = std::vector<std::pair<uint64_t, uint32_t>>;

// Where the camera stands relative to the first, and which of its casters are
// the first camera's own casters seen from there.
inline bool place(const Camera &first, const Camera &camera, const CasterIndex &index, Placement &out) {
    const auto &base = *first.scene;
    const auto &scene = *camera.scene;
    const size_t triangles = scene.triangle_count, baseTriangles = base.triangle_count;
    out.match.assign(scene.caster_count, -1);
    out.shared.assign(triangles, 0);
    auto &taken = out.taken;
    auto &pairs = out.pairs;
    auto &pairCaster = out.pairCaster;
    taken.assign(base.caster_count, 0);
    pairs.clear();
    pairCaster.clear();
    for (size_t i = 0; i < scene.caster_count; ++i) {
        const auto &caster = scene.casters[i];
        if (!valid_range(caster, triangles)) continue;
        const uint64_t key = caster_key(caster);
        // Repeated batches of one mesh pair up in draw order: the lowest
        // untaken index, which the index lists first within a key.
        int32_t found = -1;
        for (auto it = std::lower_bound(index.begin(), index.end(), std::pair<uint64_t, uint32_t>{key, 0});
             it != index.end() && it->first == key; ++it) {
            const uint32_t candidate = it->second;
            if (taken[candidate] || !same_caster(base.casters[candidate], caster) ||
                !valid_range(base.casters[candidate], baseTriangles)) continue;
            found = int32_t(candidate);
            break;
        }
        if (found < 0) continue;
        taken[size_t(found)] = 1;
        out.match[i] = found;
        size_t from[3][2], to[3][2];
        probes(caster, from);
        probes(base.casters[size_t(found)], to);
        for (int p = 0; p < 3; ++p) {
            pairs.push_back({scene.triangles[from[p][0]].position[from[p][1]],
                             base.triangles[to[p][0]].position[to[p][1]]});
            pairCaster.push_back(uint32_t(i));
        }
    }
    if (pairs.size() < 12) return false;
    auto &use = out.use;
    auto &error = out.error;
    auto &sorted = out.sorted;
    use.assign(pairs.size(), 1);
    error.assign(pairs.size(), 0.0);
    for (int round = 0; round < 4; ++round) {
        if (!fit(pairs, use, out.toScene)) return false;
        sorted.clear();
        for (size_t i = 0; i < pairs.size(); ++i) {
            error[i] = miss(out.toScene, pairs[i].from, pairs[i].to);
            if (!std::isfinite(error[i])) error[i] = 1e30;
            if (use[i]) sorted.push_back(error[i]);
        }
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        // Objects posed apart for this camera drop out; the still world stays.
        const double limit = std::max(kMatchTolerance, 3.0 * sorted[sorted.size() / 2]);
        size_t kept = 0;
        bool changed = false;
        for (size_t i = 0; i < pairs.size(); ++i) {
            const uint8_t keep = error[i] <= limit;
            changed |= keep != use[i];
            use[i] = keep;
            kept += keep;
        }
        if (kept < 12) return false;
        if (!changed) break;
    }
    // Every probe of a caster has to land: the pairs come in threes.
    size_t sharedTriangles = 0;
    for (size_t i = 0; i < pairs.size(); i += 3) {
        const uint32_t casterIndex = pairCaster[i];
        const auto &caster = scene.casters[casterIndex];
        const auto &baseCaster = base.casters[size_t(out.match[casterIndex])];
        bool lands = error[i] <= kMatchTolerance && error[i + 1] <= kMatchTolerance &&
                     error[i + 2] <= kMatchTolerance &&
                     same_surface(*camera.desc, caster.first_triangle, *first.desc, baseCaster.first_triangle);
        // Tint, UVs and physical materials can vary within one draw.
        if (lands && camera.desc->globalIllumination) {
            for (size_t j = 0; lands && j < caster.triangle_count; ++j)
                lands = same_diffuse(*camera.desc, caster.first_triangle + j, *first.desc, baseCaster.first_triangle + j);
        }
        if (!lands) {
            out.match[casterIndex] = -1;
            continue;
        }
        std::fill_n(out.shared.begin() + ptrdiff_t(caster.first_triangle), caster.triangle_count, uint8_t{1});
        sharedTriangles += caster.triangle_count;
    }
    // With little in common the cameras show different worlds.
    return sharedTriangles * 4 >= triangles;
}

inline bool same_lights(const Rigid &toScene, const native::RayDesc &camera, const native::RayDesc &first) {
    if (camera.lights.size() != first.lights.size()) return false;
    for (size_t i = 0; i < first.lights.size(); ++i) {
        const auto &a = camera.lights[i];
        const auto &b = first.lights[i];
        if (a.isPoint != b.isPoint || a.slot != b.slot || a.hasAttenuation != b.hasAttenuation ||
            std::memcmp(a.color, b.color, sizeof(a.color)) || std::memcmp(a.cosAtten, b.cosAtten, sizeof(a.cosAtten)) ||
            std::memcmp(a.distAtten, b.distAtten, sizeof(a.distAtten)) ||
            !(std::abs(a.intensity - b.intensity) <= 1e-4f * std::max(1.0f, std::abs(b.intensity)))) return false;
        if (a.isPoint) {
            if (!(miss(toScene, a.positionOrDirection, b.positionOrDirection) <= 0.25)) return false;
        } else {
            float turned[3];
            rotate(toScene, a.positionOrDirection, turned);
            for (int axis = 0; axis < 3; ++axis)
                if (!(std::abs(turned[axis] - b.positionOrDirection[axis]) <= 1e-3f)) return false;
        }
        float spot[3];
        rotate(toScene, a.spotDirection, spot);
        for (int axis = 0; axis < 3; ++axis)
            if (!(std::abs(spot[axis] - b.spotDirection[axis]) <= 1e-3f)) return false;
    }
    return true;
}
} // namespace detail

// Merges the cameras' captures into out and rewrites their descriptions to
// share it. False, with every description untouched, when the cameras do not
// show one world under the same lights: each then traces its own scene.
inline bool merge(Scene &out, std::span<const Camera> cameras) {
    using namespace detail;
    const size_t count = cameras.size();
    if (count < 2 || count > MP6RT_MAX_SCENE_CAMERAS) return false;
    const Camera &first = cameras[0];
    const bool lighting = first.desc->directLighting;
    for (const Camera &camera : cameras) {
        const auto &desc = *camera.desc;
        if (!camera.scene || desc.sharedScene || desc.focusCasterId || !desc.triangleCasterIds.empty() ||
            desc.directLighting != lighting || (desc.globalIllumination && !lighting) ||
            desc.globalIllumination != first.desc->globalIllumination ||
            desc.triangles.size() != camera.scene->triangle_count ||
            desc.triangles.data() != camera.scene->triangles || !camera.scene->casters ||
            (lighting && desc.triangleReceivers.size() != desc.triangles.size()) ||
            (!desc.triangleMasks.empty() && desc.triangleMasks.size() != desc.triangles.size()) ||
            (!desc.triangleGroups.empty() && desc.triangleGroups.size() != desc.triangles.size())) return false;
    }
    const auto &base = *first.scene;
    // Kept between calls (one thread merges: the render worker); see Placement.
    thread_local CasterIndex index;
    index.clear();
    index.reserve(base.caster_count);
    for (size_t i = 0; i < base.caster_count; ++i) index.emplace_back(caster_key(base.casters[i]), uint32_t(i));
    std::sort(index.begin(), index.end());

    thread_local std::array<Placement, MP6RT_MAX_SCENE_CAMERAS> placements;
    size_t total = base.triangle_count;
    bool groups = !first.desc->triangleGroups.empty();
    for (size_t k = 1; k < count; ++k) {
        if (!place(first, cameras[k], index, placements[k]) ||
            !same_lights(placements[k].toScene, *cameras[k].desc, *first.desc)) return false;
        for (uint8_t shared : placements[k].shared) total += !shared;
        groups |= !cameras[k].desc->triangleGroups.empty();
    }
    if (total > kMaxTriangles) return false;

    // The first camera's capture, as it is. A triangle's owners start as that
    // camera alone, and every camera whose copy landed on it joins them.
    const size_t baseCount = base.triangle_count;
    const auto &baseDesc = *first.desc;
    out.traced = false;
    out.triangles.assign(baseDesc.triangles.begin(), baseDesc.triangles.end());
    out.receivers.clear();
    if (lighting) out.receivers.assign(baseDesc.triangleReceivers.begin(), baseDesc.triangleReceivers.end());
    native::MaskedTriangle opaque{};
    opaque.maskIndex = MP6RT_OPAQUE_MASK;
    if (baseDesc.triangleMasks.empty()) out.masks.assign(baseCount, opaque);
    else out.masks.assign(baseDesc.triangleMasks.begin(), baseDesc.triangleMasks.end());
    out.groups.clear();
    if (groups) {
        if (baseDesc.triangleGroups.empty()) out.groups.assign(baseCount, uint8_t{MP6RT_GEOMETRY_WORLD});
        else out.groups.assign(baseDesc.triangleGroups.begin(), baseDesc.triangleGroups.end());
    }
    out.opacityMasks.assign(baseDesc.opacityMasks.begin(), baseDesc.opacityMasks.end());
    out.opacityTexels.assign(baseDesc.opacityTexels.begin(), baseDesc.opacityTexels.end());
    out.diffuseBlocks.assign(baseDesc.diffuseBlocks.begin(), baseDesc.diffuseBlocks.end());
    thread_local std::vector<uint8_t> owners;
    owners.assign(baseCount, uint8_t{1});
    out.triangles.reserve(total);
    out.masks.reserve(total);
    if (lighting) out.receivers.reserve(total);
    if (groups) out.groups.reserve(total);

    for (size_t k = 1; k < count; ++k) {
        const auto &scene = *cameras[k].scene;
        const auto &desc = *cameras[k].desc;
        const auto &placement = placements[k];
        const uint8_t bit = uint8_t(1u << k);
        for (size_t i = 0; i < scene.caster_count; ++i) {
            if (placement.match[i] < 0) continue;
            const auto &baseCaster = base.casters[size_t(placement.match[i])];
            for (size_t t = 0; t < baseCaster.triangle_count; ++t) owners[baseCaster.first_triangle + t] |= bit;
        }
        // What is left is this camera's own: moved into the scene's space.
        size_t maskBase = SIZE_MAX, diffuseBase = SIZE_MAX;
        for (size_t t = 0; t < scene.triangle_count; ++t) {
            if (placement.shared[t]) continue;
            native::ShadowTriangle moved;
            for (int v = 0; v < 3; ++v) {
                double point[3];
                apply(placement.toScene, desc.triangles[t].position[v], point);
                for (int a = 0; a < 3; ++a) moved.position[v][a] = float(point[a]);
            }
            out.triangles.push_back(moved);
            native::MaskedTriangle mask = desc.triangleMasks.empty() ? opaque : desc.triangleMasks[t];
            if (mask.maskIndex != MP6RT_OPAQUE_MASK) {
                if (maskBase == SIZE_MAX) {
                    // This camera's opacity atlas follows the ones before it.
                    maskBase = out.opacityMasks.size();
                    const uint32_t texelBase = uint32_t(out.opacityTexels.size());
                    for (auto entry : desc.opacityMasks) {
                        entry.texelOffset += texelBase;
                        out.opacityMasks.push_back(entry);
                    }
                    out.opacityTexels.insert(out.opacityTexels.end(), desc.opacityTexels.begin(),
                                             desc.opacityTexels.end());
                }
                mask.maskIndex += uint32_t(maskBase);
            }
            mask.authoredOpacity = (mask.authoredOpacity & 255u) | (uint32_t(bit) << MP6RT_CAMERA_OWNER_SHIFT);
            out.masks.push_back(mask);
            if (lighting) {
                native::Receiver receiver = desc.triangleReceivers[t];
                if (receiver.diffuseMap) {
                    if (receiver.diffuseMap > desc.diffuseBlocks.size()) return false;
                    if (diffuseBase == SIZE_MAX) {
                        diffuseBase = out.diffuseBlocks.size();
                        if (diffuseBase + desc.diffuseBlocks.size() > MP6RT_MAX_DIFFUSE_BLOCKS) return false;
                        out.diffuseBlocks.insert(out.diffuseBlocks.end(), desc.diffuseBlocks.begin(), desc.diffuseBlocks.end());
                    }
                    receiver.diffuseMap += uint32_t(diffuseBase);
                }
                for (auto &normal : receiver.normal) rotate(placement.toScene, normal, normal);
                out.receivers.push_back(receiver);
            }
            if (groups)
                out.groups.push_back(desc.triangleGroups.empty() ? uint8_t{MP6RT_GEOMETRY_WORLD}
                                                                 : desc.triangleGroups[t]);
        }
    }
    if (out.opacityMasks.size() > MP6RT_MAX_OPACITY_MASKS || out.opacityTexels.size() > MP6RT_MAX_OPACITY_TEXELS)
        return false;
    const uint8_t everyone = uint8_t((1u << count) - 1u);
    for (size_t t = 0; t < baseCount; ++t) {
        if (owners[t] != everyone) out.masks[t].authoredOpacity |= uint32_t(owners[t]) << MP6RT_CAMERA_OWNER_SHIFT;
    }

    // Every description now reads the one scene, from where its camera stands.
    for (size_t k = 0; k < count; ++k) {
        auto &desc = *cameras[k].desc;
        std::memset(desc.sceneFromView, 0, sizeof(desc.sceneFromView));
        for (int a = 0; a < 3; ++a) desc.sceneFromView[a][a] = 1.0f;
        if (k) {
            const Rigid &toScene = placements[k].toScene;
            for (int a = 0; a < 3; ++a) {
                for (int b = 0; b < 3; ++b) desc.sceneFromView[a][b] = float(toScene.r[a][b]);
                desc.sceneFromView[a][3] = float(toScene.t[a]);
            }
            // The cameras agree on the lights (same_lights): use the first's.
            std::copy_n(first.lights, first.desc->lights.size(), cameras[k].lights);
            double position[3];
            apply(toScene, desc.authoredProjector.position, position);
            for (int a = 0; a < 3; ++a) desc.authoredProjector.position[a] = float(position[a]);
            // Rows take a view vector to the projector: first back from the scene.
            for (auto &row : desc.authoredProjector.axes) {
                const double x = row[0], y = row[1], z = row[2];
                for (int b = 0; b < 3; ++b)
                    row[b] = float(x * toScene.r[b][0] + y * toScene.r[b][1] + z * toScene.r[b][2]);
            }
        }
        desc.triangles = out.triangles;
        desc.triangleReceivers = lighting ? std::span<const native::Receiver>{out.receivers}
                                          : std::span<const native::Receiver>{};
        desc.triangleMasks = out.masks;
        desc.triangleGroups = out.groups;
        desc.opacityMasks = out.opacityMasks;
        desc.opacityTexels = out.opacityTexels;
        desc.diffuseBlocks = out.diffuseBlocks;
        desc.sharedScene = true;
        desc.followPrevious = k != 0;
        desc.cameraBit = 1u << k;
    }
    return true;
}
} // namespace mp6::rt::shared
