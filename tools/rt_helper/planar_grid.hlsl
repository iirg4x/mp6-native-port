#define MP6RT_BUILD_PLANAR_GRID
#include "scene_visibility.hlsli"

// The grouped vertex buffer includes every triangle in the current TLAS.
ByteAddressBuffer planarVertices : register(t7);
RWByteAddressBuffer planarGridWrite : register(u2);

// The plane constants are float-rounded on the host. Work in bounded camera
// coordinates and enlarge the clipped slab and row spans before integer conversion.
static const float kGridCoordinateGuard = 0.04;
static const float kGridFootprintGuard = 0.08;
static const float kMaxAoTravelPerRise = 20.1;
static const float kGridCellGuard = 0.005;
static const uint kGridSize = 64;
static const uint kGridInvalid = 256;
groupshared uint localPlanarGrid[257];

struct PlanarPolygon {
    float3 vertices[5];
    uint count;
};

PlanarPolygon clipPlanarPolygon(PlanarPolygon polygon, float edge, bool above) {
    PlanarPolygon result = (PlanarPolygon)0;
    for (uint i = 0; i < polygon.count; ++i) {
        const float3 a = polygon.vertices[i];
        const float3 b = polygon.vertices[i + 1 == polygon.count ? 0 : i + 1];
        const bool keepA = above ? a.z >= edge : a.z <= edge;
        const bool keepB = above ? b.z >= edge : b.z <= edge;
        if (keepA) result.vertices[result.count++] = a;
        if (keepA != keepB) {
            const float fraction = saturate((edge - a.z) / (b.z - a.z));
            result.vertices[result.count++] = float3(lerp(a.xy, b.xy, fraction), edge);
        }
    }
    return result;
}

uint rangeBits(uint low, uint high) {
    return (0xffffffffu << low) & (0xffffffffu >> (31 - high));
}

void markPlanarRow(uint row, uint x0, uint x1, uint word) {
    if (x0 < 32) InterlockedOr(localPlanarGrid[4 * row + word], rangeBits(x0, min(x1, 31)));
    if (x1 >= 32) InterlockedOr(localPlanarGrid[4 * row + word + 1], rangeBits(max(x0, 32) - 32, x1 - 32));
}

void markPlanarFootprint(PlanarPolygon polygon, float2 padding, uint word) {
    if (polygon.count == 0) return;
    float2 lower = float2(1e20, 1e20), upper = -lower;
    for (uint i = 0; i < polygon.count; ++i) {
        const float2 p = (polygon.vertices[i].xy - float2(planarX.w, planarY.w)) * planarScale.xy;
        polygon.vertices[i].xy = p;
        lower = min(lower, p);
        upper = max(upper, p);
    }
    const float2 pad = (max(padding, 0) + kGridFootprintGuard) * planarScale.xy + kGridCellGuard;
    lower -= pad;
    upper += pad;
    if (any(upper < 0) || any(lower >= kGridSize)) return;
    const uint2 first = uint2(clamp(lower, 0, kGridSize - 1));
    const uint2 last = uint2(clamp(upper, 0, kGridSize - 1));
    if (last.x - first.x <= 1 && last.y - first.y <= 1) {
        for (uint row = first.y; row <= last.y; ++row) markPlanarRow(row, first.x, last.x, word);
        return;
    }

    // Clip each edge to the padded row, including horizontal edges and ties.
    // The resulting min/max covers the whole convex clipped polygon in that row.
    for (uint row = first.y; row <= last.y; ++row) {
        const float y0 = float(row) - pad.y;
        const float y1 = float(row + 1) + pad.y;
        float x0 = 1e20, x1 = -1e20;
        for (uint i = 0; i < polygon.count; ++i) {
            float2 a = polygon.vertices[i].xy;
            float2 b = polygon.vertices[i + 1 == polygon.count ? 0 : i + 1].xy;
            if (a.y > b.y) {
                const float2 temp = b;
                b = a;
                a = temp;
            }
            if (a.y > y1 || b.y < y0) continue;
            if (b.y - a.y <= kGridCellGuard) {
                x0 = min(x0, min(a.x, b.x));
                x1 = max(x1, max(a.x, b.x));
                continue;
            }
            const float2 t = saturate((float2(y0, y1) - a.y) / (b.y - a.y));
            const float2 x = lerp(a.x, b.x, t);
            x0 = min(x0, min(x.x, x.y));
            x1 = max(x1, max(x.x, x.y));
        }
        if (x0 > x1) continue;
        x0 -= pad.x;
        x1 += pad.x;
        if (x0 < kGridSize && x1 >= 0) {
            markPlanarRow(row, uint(max(x0, 0)), uint(min(x1, kGridSize - 1)), word);
        }
    }
}

uint planarRole(uint index) {
    [unroll]
    for (uint group = 0; group < 4; ++group) {
        const uint4 range = planarRanges[group];
        const bool4 belongs = index < (range & 0x00ffffffu);
        if (belongs.x) return range.x >> 24;
        if (belongs.y) return range.y >> 24;
        if (belongs.z) return range.z >> 24;
        if (belongs.w) return range.w >> 24;
    }
    return 0;
}

void markPlanarTriangle(uint index) {
    const uint address = index * 36;
    const uint3 a = planarVertices.Load3(address);
    const uint3 b = planarVertices.Load3(address + 12);
    const uint3 c = planarVertices.Load3(address + 24);
    const uint limit = asuint(8192.0);
    const uint3 magnitude = max(max(a & 0x7fffffffu, b & 0x7fffffffu), c & 0x7fffffffu);
    if (any(magnitude > limit)) {
        InterlockedOr(localPlanarGrid[kGridInvalid], 1);
        return;
    }
    const uint role = planarRole(index);
    const bool castsAo = planarEnabled.x && (role & kAmbientCaster);
    const bool castsShadow = planarEnabled.y && (role & kWorldCaster);
    if (!castsAo && !castsShadow) return;

    const float3 vertices[3] = {asfloat(a), asfloat(b), asfloat(c)};
    PlanarPolygon projected = (PlanarPolygon)0;
    projected.count = 3;
    float low = 1e20, high = -1e20;
    [unroll]
    for (uint i = 0; i < 3; ++i) {
        const float h = dot(planarUp.xyz, vertices[i]);
        projected.vertices[i].z = h;
        low = min(low, h);
        high = max(high, h);
    }
    const float aoBottom = planarAoConfig.x - kGridCoordinateGuard;
    const float aoTop = planarAoConfig.y + kGridCoordinateGuard;
    const float shadowBottom = planarShadowConfig.x - kGridCoordinateGuard;
    const float shadowTop = planarShadowConfig.y + kGridCoordinateGuard;
    const bool paintsAo = castsAo && high >= aoBottom && low <= aoTop;
    const bool paintsShadow = castsShadow && high >= shadowBottom && low <= shadowTop;
    if (!paintsAo && !paintsShadow) return;
    [unroll]
    for (uint j = 0; j < 3; ++j) {
        projected.vertices[j].xy = float2(dot(planarX.xyz, vertices[j]), dot(planarY.xyz, vertices[j]));
    }
    if (paintsAo) {
        PlanarPolygon poly = projected;
        if (low < aoBottom) poly = clipPlanarPolygon(poly, aoBottom, true);
        if (high > aoTop) poly = clipPlanarPolygon(poly, aoTop, false);
        // The most grazing AO ray has normal component 0.25. An accepted
        // receiver normal has plane alignment above 0.98, so even this ray
        // rises by more than 0.05 per unit distance. Its lateral reach is
        // bounded by both the ray length and the height available to it.
        const float reach = min(1.001 * planarAoConfig.w,
                                (high + 0.04 + kGridCoordinateGuard - planarAoConfig.z) * kMaxAoTravelPerRise) + 0.08;
        markPlanarFootprint(poly, reach.xx, 0);
    }
    if (paintsShadow) {
        PlanarPolygon poly = projected;
        if (low < shadowBottom) poly = clipPlanarPolygon(poly, shadowBottom, true);
        if (high > shadowTop) poly = clipPlanarPolygon(poly, shadowTop, false);
        const float rise = max(0.0, min(high, shadowTop) + 0.04 + kGridCoordinateGuard - planarShadowConfig.z);
        // Project along the central light direction, then expand for every
        // sampled direction and every accepted origin in the receiver slab.
        const float2 reach = rise * planarCone.zw + 0.20 * abs(planarCone.xy) + 0.08;
        for (uint k = 0; k < poly.count; ++k) {
            poly.vertices[k].xy -= (poly.vertices[k].z - planarUp.w) * planarCone.xy;
        }
        markPlanarFootprint(poly, reach, 2);
    }
}

[numthreads(64, 1, 1)]
void buildPlanarGrid(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    [unroll]
    for (uint i = 0; i < 4; ++i) localPlanarGrid[lane * 4 + i] = 0;
    if (lane == 0) localPlanarGrid[kGridInvalid] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < planarEnabled.z) markPlanarTriangle(id.x);
    GroupMemoryBarrierWithGroupSync();
    [unroll]
    for (uint j = 0; j < 4; ++j) {
        const uint word = lane * 4 + j;
        const uint bits = localPlanarGrid[word];
        if (bits) planarGridWrite.InterlockedOr(word * 4, bits);
    }
    if (lane == 0 && localPlanarGrid[kGridInvalid]) planarGridWrite.InterlockedOr(kGridInvalid * 4, 1);
}
