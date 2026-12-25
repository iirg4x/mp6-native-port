// Both the hardware query and its conservative cull use these TLAS instance masks.
static const uint kWorldOnlyCaster = 16;
static const uint kWorldCaster = 1 | kWorldOnlyCaster | 32;
static const uint kAmbientCaster = kWorldCaster | 64 | 128;

#if defined(MP6RT_PLANAR_VISIBILITY) || defined(MP6RT_BUILD_PLANAR_GRID)
// Matches PlanarGridParameters in planar_visibility.hpp.
cbuffer PlanarParameters : register(b1) {
    float4 planarX;
    float4 planarY;
    float4 planarUp;
    float4 planarScale;
    uint4 planarEnabled; // AO, shadow light slots, triangle count, reserved.
    float4 planarAoConfig;
    float4 planarShadowConfig;
    float4 planarCone;
    uint4 planarRanges[4]; // Low 24 bits end triangle, high 8 bits instance mask.
};
#endif

#ifdef MP6RT_PLANAR_VISIBILITY
static const float kMinimumPlaneAlignment = 0.98;
cbuffer PlanarRows : register(b2) {
    uint4 planarBlocked[64]; // Two AO words followed by two shadow words.
    uint planarInvalid;
};

bool planarClear(float3 position, float3 origin, float3 normal, bool ao) {
    if (!(abs(dot(planarUp.xyz, position) - planarUp.w) <= planarScale.z) ||
        !(dot(planarUp.xyz, normal) > kMinimumPlaneAlignment) || !all(abs(position) <= 8192.0)) return false;
    const float2 uv = (float2(dot(planarX.xyz, origin), dot(planarY.xyz, origin)) -
                       float2(planarX.w, planarY.w)) * planarScale.xy;
    if (!all(uv >= 0) || !all(uv < 64) || planarInvalid) return false;
    const uint2 cell = uint2(uv);
    const uint word = (cell.x >> 5) + (ao ? 0 : 2);
    return (planarBlocked[cell.y][word] & (1u << (cell.x & 31))) == 0;
}

bool planarWaveClear(bool certified) {
#ifndef MP6RT_NO_WAVE_OPS
    return WaveActiveAllTrue(certified);
#else
    return certified;
#endif
}
#endif
