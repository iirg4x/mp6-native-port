// Camera depth and view-space triangles describe the same raster frame.
struct Light {
    float3 positionOrDirection;
    uint isPoint;
    float intensity;
    float3 color;
    uint slot;
    float3 spotDirection;
    float3 cosAtten;
    uint hasAttenuation;
    float3 distAtten;
    float padding;
};

struct Receiver {
    float3 cornerNormal0;
    float3 cornerNormal1;
    float3 cornerNormal2;
    uint lightMask;
    float3 ambient;
    uint attenuation;
    uint diffuse;
    uint diffuseMap;
    uint pbr;
};

struct MaskedTriangle {
    float2 cornerUv0;
    float2 cornerUv1;
    float2 cornerUv2;
    uint maskIndex;
    uint authoredOpacity;
};

struct OpacityMask {
    uint texelOffset;
    uint width;
    uint height;
    uint wrapS;
    uint wrapT;
    uint filter;
    uint compare0;
    uint reference0;
    uint operation;
    uint compare1;
    uint reference1;
};

struct SceneHit {
    uint primitiveIndex;
    float2 bary;
    float distance;
};

cbuffer Parameters : register(b0) {
    row_major float4x4 inverseProjection;
    float4 viewport;
    float depthMin;
    float depthRange;
    float clearDepth;
    float rayBias;
    uint2 outputSize;
    uint lightCount;
    uint focusCasterId;
    uint4 rect;
    float maxDistance;
    float aoRadius;
    float aoBias;
    uint effects;
    float3 authoredShadowPosition;
    uint maskedGroups;
    row_major float3x3 authoredShadowAxes;
    float4 authoredShadowFrustum;
    uint4 geometry[14]; // first triangle, first UV, opaque count, first receiver
    Light lights[8];
    uint2 dispatchOrigin;
    float4 projectorCasterSlopes;
    float3 projectorEmitterAxisStretch;
    float projectorCasterMinDepth;
    float projectorCoordinatePad;
    row_major float3x4 sceneFromView; // this camera's view space to the scene's
    uint cameraBit;      // this camera among a masked triangle's owners
    uint ownedGroups;    // instance masks of the groups with owned triangles
};

#include "scene_visibility.hlsli"

// Match the native MP6RT_EFFECT_* flags.
static const uint kEffectShadows = 1;
static const uint kEffectAo = 2;
static const uint kEffectLighting = 4;
static const uint kEffectSoftShadows = 8;
static const uint kEffectAuthoredShadows = 16;
static const uint kEffectGi = 32;
// Set by the helper: the geometry is a scene shared by several cameras, in
// the space sceneFromView leads to. Without it the scene is this camera's own.
static const uint kEffectSharedScene = 0x8000;
// Match MP6RT_RECEIVER_* and the game's lighting-coverage composite.
static const uint kSpotAttenuation = 1;
static const uint kColorScale2 = 8; // Direct receivers only. Projectors use this bit for world shadows.
static const uint kProjectedCutout = 1; // Only for authored receivers.
static const uint kShadowOnlyReceiver = 2;
static const uint kAuthoredShadowReceiver = 4;
static const uint kProjectedWorldShadow = 8;
static const uint kProjectedFill = 16;
static const uint kCharacterFill = 16; // Non-projector receivers only.
static const uint kProjectedReverse = 32;
static const uint kProjectedOverShade = 128;
static const uint kProjectedEdgeAA = 256;
static const uint kProjectedContact = 512;
static const uint kNativeContactReceiver = 64;
static const uint kFillShift = 8;
static const uint kConvexOwnerShift = 16;
static const uint kRelitCoverage = 1;
static const uint kShadowOnlyCoverage = 2;
static const uint kAuthoredUiCoverage = 3;
static const uint kAuthoredWorldCoverage = 4;
static const uint kRelitScale2Coverage = 5;
static const uint kDielectricCoverage = 6;
static const uint kMetalCoverage = 7;
static const uint kPbr = 0x100;
static const uint kMetal = 0x200;
// Match the instance masks used to build the TLAS.
static const uint kAuthoredCaster = 2 | 32 | 64;
static const uint kAnyReceiver = 7;
static const uint kTranslucentCaster = 8;
static const float4 kUnoccluded = float4(1, 0, 1, 1);

RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depthTexture : register(t1);
StructuredBuffer<uint> casterIds : register(t2);
StructuredBuffer<Receiver> receivers : register(t3);
StructuredBuffer<MaskedTriangle> maskedTriangles : register(t4);
StructuredBuffer<OpacityMask> opacityMasks : register(t5);
ByteAddressBuffer opacityTexels : register(t6);
StructuredBuffer<uint4> diffuseBlocks : register(t8);
RWTexture2D<float4> visibility : register(u0);
RWTexture2D<uint4> lighting : register(u1);

float3 scenePoint(float3 viewPoint) {
    return (effects & kEffectSharedScene) ? mul(sceneFromView, float4(viewPoint, 1)) : viewPoint;
}

float3 sceneVector(float3 viewVector) {
    return (effects & kEffectSharedScene) ? mul(sceneFromView, float4(viewVector, 0)) : viewVector;
}

// The inverse rotation: sample patterns are laid out in the camera's own view
// space, as they are without a shared scene, and then turned into the scene's.
float3 viewVector(float3 sceneDirection) {
    return (effects & kEffectSharedScene) ? mul(sceneDirection, (float3x3)sceneFromView) : sceneDirection;
}

// Another camera's own geometry (its player, in a split-screen race) is not
// in this camera's picture, so it neither blocks nor receives its rays.
bool cameraDraws(uint authoredOpacity) {
    uint owners = authoredOpacity >> 8;
    return owners == 0 || (owners & cameraBit) != 0;
}

float wrapCoordinate(float value, uint wrap) {
    if (wrap == 1) {
        return frac(value);
    }
    if (wrap == 2) {
        return 1 - abs(2 * frac(0.5 * value) - 1);
    }
    return saturate(value);
}

int wrapTexel(int index, int size, uint wrap) {
    // wrapCoordinate puts both bilinear taps in [-1, size]. Crossing a
    // repeating edge needs just one correction, including for non-power-of-two maps.
    if (wrap == 1) return index < 0 ? index + size : (index >= size ? index - size : index);
    return clamp(index, 0, size - 1);
}

uint loadOpacity(uint address) {
    return (opacityTexels.Load(address & ~3u) >> ((address & 3u) * 8)) & 255u;
}

uint sampleOpacity(OpacityMask mask, float2 uv) {
    float2 wrapped = float2(wrapCoordinate(uv.x, mask.wrapS), wrapCoordinate(uv.y, mask.wrapT));
    float2 texel = wrapped * float2(mask.width, mask.height);
    if (!mask.filter) {
        int2 pixel = int2(floor(texel));
        uint x = wrapTexel(pixel.x, mask.width, mask.wrapS);
        uint y = wrapTexel(pixel.y, mask.height, mask.wrapT);
        return loadOpacity(mask.texelOffset + y * mask.width + x);
    }
    texel -= 0.5;
    int2 low = int2(floor(texel));
    float2 blend = frac(texel);
    uint x0 = wrapTexel(low.x, mask.width, mask.wrapS);
    uint x1 = wrapTexel(low.x + 1, mask.width, mask.wrapS);
    uint row0 = mask.texelOffset + wrapTexel(low.y, mask.height, mask.wrapT) * mask.width;
    uint row1 = mask.texelOffset + wrapTexel(low.y + 1, mask.height, mask.wrapT) * mask.width;
    float upper = lerp(loadOpacity(row0 + x0), loadOpacity(row0 + x1), blend.x);
    float lower = lerp(loadOpacity(row1 + x0), loadOpacity(row1 + x1), blend.x);
    return uint(round(lerp(upper, lower, blend.y)));
}

bool compareOpacity(uint alpha, uint reference, uint mode) {
    switch (mode) {
        case 1: return alpha < reference;
        case 2: return alpha == reference;
        case 3: return alpha <= reference;
        case 4: return alpha > reference;
        case 5: return alpha != reference;
        case 6: return alpha >= reference;
        default: return mode == 7; // Always; GX_NEVER is zero.
    }
}

bool acceptsMaskedHit(uint primitiveIndex, float2 bary) {
    MaskedTriangle mapping = maskedTriangles[primitiveIndex];
    if (mapping.maskIndex == 0xffffffffu) {
        return true; // opaque, among the masked only for its owners
    }
    float2 uv = (1 - bary.x - bary.y) * mapping.cornerUv0 +
                bary.x * mapping.cornerUv1 + bary.y * mapping.cornerUv2;
    if (!all(isfinite(uv))) {
        return false;
    }
    OpacityMask mask = opacityMasks[mapping.maskIndex];
    uint alpha = sampleOpacity(mask, uv);
    bool first = compareOpacity(alpha, mask.reference0, mask.compare0);
    bool second = compareOpacity(alpha, mask.reference1, mask.compare1);
    switch (mask.operation) {
        case 0: return first && second;
        case 1: return first || second;
        case 2: return first != second;
        default: return first == second;
    }
}

bool traceScene(RayDesc ray, uint instanceMask, bool nearest, out SceneHit hit,
                bool receiverIndex = false, uint skipOwner = 0, bool projectCutouts = false) {
    hit = (SceneHit)0;
    uint flags = nearest ? RAY_FLAG_NONE : RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH;
    bool opaqueProjection = instanceMask == kAuthoredCaster && !projectCutouts;
    bool owned = (ownedGroups & instanceMask) != 0;
    if (!skipOwner && !owned && (opaqueProjection || !(maskedGroups & instanceMask))) {
        // GX normally projects the whole mesh. Only opted-in surfaces
        // use the same cutout test as camera and world rays.
        flags |= opaqueProjection ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_CULL_NON_OPAQUE;
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> opaque;
        opaque.TraceRayInline(scene, flags, instanceMask, ray);
        opaque.Proceed();
        if (opaque.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
            return false;
        }
        uint4 layout = geometry[opaque.CommittedInstanceID()];
        uint firstPrimitive = (receiverIndex ? layout.w : layout.x) + (opaque.CommittedGeometryIndex() != 0 ? layout.z : 0);
        hit.primitiveIndex = firstPrimitive + opaque.CommittedPrimitiveIndex();
        hit.bary = opaque.CommittedTriangleBarycentrics();
        hit.distance = opaque.CommittedRayT();
        return true;
    }

    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    if (skipOwner) flags |= RAY_FLAG_FORCE_NON_OPAQUE;
    query.TraceRayInline(scene, flags, instanceMask, ray);
    while (query.Proceed()) {
        // A smooth convex receiver can see its own facets at a grazing
        // angle. Ignore only that object's triangles and keep searching
        // for other blockers, including ones behind the rejected hit.
        if (skipOwner) {
            uint4 group = geometry[query.CandidateInstanceID()];
            bool opaque = group.z != 0 && query.CandidateGeometryIndex() == 0;
            if (group.w != 0xffffffffu) {
                uint index = group.w + query.CandidatePrimitiveIndex() + (opaque ? 0 : group.z);
                if ((receivers[index].attenuation >> kConvexOwnerShift) == skipOwner) continue;
            }
            if (opaque) {
                query.CommitNonOpaqueTriangleHit();
                continue;
            }
        }
        // The remaining candidates have opacity or camera ownership data.
        uint maskIndex = query.CandidatePrimitiveIndex() + geometry[query.CandidateInstanceID()].y;
        if (owned && !cameraDraws(maskedTriangles[maskIndex].authoredOpacity)) {
            continue;
        }
        if (opaqueProjection || acceptsMaskedHit(maskIndex, query.CandidateTriangleBarycentrics())) {
            query.CommitNonOpaqueTriangleHit();
        }
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
        return false;
    }
    uint4 layout = geometry[query.CommittedInstanceID()];
    uint firstPrimitive = (receiverIndex ? layout.w : layout.x) + (query.CommittedGeometryIndex() != 0 ? layout.z : 0);
    hit.primitiveIndex = firstPrimitive + query.CommittedPrimitiveIndex();
    hit.bary = query.CommittedTriangleBarycentrics();
    hit.distance = query.CommittedRayT();
    return true;
}

static const uint kTerrainDecal = 1;
static const uint kRaisedSpace = 2;

bool loadViewPosition(int2 pixel, out float3 position, out uint decal) {
    position = 0;
    decal = 0;
    float2 uv = (float2(pixel) + 0.5 - viewport.xy) / viewport.zw;
    if (any(pixel < int2(rect.xy)) || any(pixel >= int2(rect.zw)) || any(uv < 0) || any(uv >= 1)) {
        return false;
    }

    // Negative values carry restored terrain depth. Raised board spaces
    // spanning holes in that terrain carry their own depth in [2,3].
    float encodedDepth = depthTexture.Load(int3(pixel, 0));
    bool raised = encodedDepth >= 2.0;
    float depth = raised ? encodedDepth - 2.0 : abs(encodedDepth);
    if (!isfinite(depth) || depth == clearDepth) {
        return false;
    }

    float4 ndc = float4(uv.x * 2 - 1, 1 - uv.y * 2, (depth - depthMin) / depthRange, 1);
    // The inverse projection is shared by receiver, shadow and AO rays.
    // Small rounding differences here can move a sample across a silhouette.
    // Keep only reconstruction precise, including the viewport transform.
    precise float4 view = mul(inverseProjection, ndc);
    if (abs(view.w) < 1e-10) {
        return false;
    }
    position = view.xyz / view.w;
    decal = raised ? kRaisedSpace : ((asuint(encodedDepth) >> 31) * kTerrainDecal);
    return all(isfinite(position));
}

float3 surfaceDerivative(int2 pixel, int2 step, float3 center) {
    float3 forward, backward;
    uint unusedDecal;
    bool validForward = loadViewPosition(pixel + step, forward, unusedDecal);
    bool validBackward = loadViewPosition(pixel - step, backward, unusedDecal);
    // Prefer a sample on the same surface at foreground/background boundaries.
    if (validForward && (!validBackward || abs(forward.z - center.z) <= abs(center.z - backward.z))) {
        return forward - center;
    }
    return validBackward ? center - backward : 0;
}

// Eight equal-area radial strata shared by all direct lights.
static const uint kShadowSamples = 8;
static const float2 kShadowDisk[kShadowSamples] = {
    float2( 0.25000000,  0.00000000),
    float2(-0.31929009,  0.29249588),
    float2( 0.04887247, -0.55687654),
    float2( 0.40244448,  0.52491756),
    float2(-0.73853511, -0.13063646),
    float2( 0.69960493, -0.44503139),
    float2(-0.23400416,  0.87048380),
    float2(-0.44627131, -0.85926825),
};
static const float kDirectionalEmitterCos = 0.99904822; // 2.5-degree half-angle
static const float kPositionalEmitterRadius = 7.0; // GX world units
static const float kWorldProjectorSlope = 0.04366094; // tan(2.5 degrees)
static const float kUiProjectorSlope = 0.07870171; // tan(4.5 degrees)

void rotateSampleFrame(uint2 pixel, inout float3 tangent, inout float3 bitangent) {
    // Jimenez's interleaved gradient noise distributes sample angles across
    // adjacent pixels and gives a stationary view the same result every frame.
    float phase = frac(52.9829189 * frac(dot(float2(pixel), float2(0.06711056, 0.00583715))));
    float s, c;
    sincos(6.28318530718 * phase, s, c);
    float3 rotatedTangent = c * tangent + s * bitangent;
    bitangent = c * bitangent - s * tangent;
    tangent = rotatedTangent;
}

void emitterFrame(float3 direction, out float3 tangent, out float3 bitangent) {
    // Continuous around the forward hemisphere. Only at the opposite pole
    // is the orientation undefined, since a disk is rotationally symmetric.
    if (direction.z < -0.99999) {
        tangent = normalize(float3(1, 0, 0) - direction.x * direction);
        bitangent = cross(direction, tangent);
        return;
    }
    float inv = rcp(1.0 + direction.z);
    float xy = -direction.x * direction.y * inv;
    tangent = float3(1.0 - direction.x * direction.x * inv, xy, -direction.x);
    bitangent = float3(xy, 1.0 - direction.y * direction.y * inv, -direction.y);
}

bool clipToPlane(float side, float rate, inout float rayStart, inout float rayEnd) {
    if (abs(rate) < 1e-8) return side >= 0;
    float t = -side / rate;
    if (rate > 0) {
        rayStart = max(rayStart, t);
    } else {
        rayEnd = min(rayEnd, t);
    }
    return rayEnd > rayStart;
}

bool clipToProjector(float3 position, float3 direction, inout float rayStart, inout float rayEnd) {
    float3 p = mul(authoredShadowAxes, position - authoredShadowPosition);
    float3 d = mul(authoredShadowAxes, direction);
    float2 sides = -p.z * authoredShadowFrustum.xy;
    float2 slopes = -d.z * authoredShadowFrustum.xy;
    // Explicit sequencing preserves the accumulated interval across HLSL
    // versions with different logical-operator short-circuit behavior.
    if (!clipToPlane(-p.z - authoredShadowFrustum.z, -d.z, rayStart, rayEnd)) return false;
    if (!clipToPlane(authoredShadowFrustum.w + p.z, d.z, rayStart, rayEnd)) return false;
    if (!clipToPlane(sides.x + p.x, slopes.x + d.x, rayStart, rayEnd)) return false;
    if (!clipToPlane(sides.x - p.x, slopes.x - d.x, rayStart, rayEnd)) return false;
    if (!clipToPlane(sides.y + p.y, slopes.y + d.y, rayStart, rayEnd)) return false;
    return clipToPlane(sides.y - p.y, slopes.y - d.y, rayStart, rayEnd);
}

float authoredTransmission(RayDesc ray, bool projectCutouts, out bool focusHit) {
    focusHit = false;
    const uint flags = focusCasterId ? RAY_FLAG_NONE : RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, flags, kAuthoredCaster | kTranslucentCaster, ray);
    float transmission = 1;
    while (query.Proceed()) {
        uint4 layout = geometry[query.CandidateInstanceID()];
        uint primitive = query.CandidatePrimitiveIndex();
        uint packedOpacity = maskedTriangles[layout.y + primitive].authoredOpacity;
        if (!cameraDraws(packedOpacity)) {
            continue;
        }
        uint alpha = packedOpacity & 255u;
        if (alpha == 0) {
            // Opaque cutouts can share a scene with translucent casters.
            if (projectCutouts && !acceptsMaskedHit(layout.y + primitive, query.CandidateTriangleBarycentrics()))
                continue;
            query.CommitNonOpaqueTriangleHit();
            continue;
        }
        transmission *= 1 - float(alpha) * (1.0 / 255.0);
        if (focusCasterId)
            focusHit = focusHit || casterIds[layout.x + primitive] == focusCasterId;
    }
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        if (focusCasterId) {
            uint4 layout = geometry[query.CommittedInstanceID()];
            uint firstPrimitive = layout.x + (query.CommittedGeometryIndex() != 0 ? layout.z : 0);
            focusHit = focusHit || casterIds[firstPrimitive + query.CommittedPrimitiveIndex()] == focusCasterId;
        }
        return 0;
    }
    return transmission;
}

float shadowRayVisibility(float3 position, float3 direction, float rayStart, float rayEnd, uint instanceMask,
                          uint skipOwner, bool projectCutouts, out bool focusHit) {
    focusHit = false;
    if (rayEnd <= rayStart || (instanceMask == kAuthoredCaster &&
                              !clipToProjector(position, direction, rayStart, rayEnd))) return 1;
    RayDesc ray;
    ray.Origin = position;
    ray.Direction = direction;
    ray.TMin = rayStart;
    ray.TMax = rayEnd;
    if (instanceMask == kAuthoredCaster && (maskedGroups & kTranslucentCaster))
        return authoredTransmission(ray, projectCutouts, focusHit);
    SceneHit hit;
    if (!traceScene(ray, instanceMask, focusCasterId != 0, hit, false, skipOwner, projectCutouts)) return 1;
    if (focusCasterId) focusHit = casterIds[hit.primitiveIndex] == focusCasterId;
    return 0;
}

float emitterVisibility(bool isPoint, float3 position, float3 direction, float distanceToLight,
                        float3 normal, bool validNormal, uint instanceMask, float emitterRadius,
                        uint2 pixel, uint skipOwner, uint projectorFlags, out bool focusHit
#ifdef MP6RT_PLANAR_VISIBILITY
                        , uint slot
#endif
) {
    bool reverseProjector = (projectorFlags & kProjectedReverse) != 0;
    bool projectCutouts = (projectorFlags & kProjectedCutout) != 0;
    // A world receiver with a valid normal already starts above its plane.
    // A second full-size gap along the ray skips soles and thin plant stems.
    // Keep a precision floor for large coordinates and the original interval
    // for projectors and degenerate receivers without a normal offset.
    float coord = max(abs(position.x), max(abs(position.y), abs(position.z)));
    float rayStart = validNormal && instanceMask != kAuthoredCaster
        ? min(rayBias, max(0.035, 1.6e-5 * coord)) : rayBias;
    float centerEnd = isPoint && !reverseProjector ? min(maxDistance, distanceToLight - rayBias) : maxDistance;
    if (!(effects & kEffectSoftShadows) || focusCasterId) {
        if (reverseProjector) direction = -direction;
        return shadowRayVisibility(position, direction, rayStart, centerEnd, instanceMask, skipOwner, projectCutouts, focusHit);
    }

    focusHit = false;
#ifdef MP6RT_PLANAR_VISIBILITY
    const bool eligible = validNormal && !isPoint && instanceMask != kAuthoredCaster && slot < 8 &&
                          (planarEnabled.y & (1u << slot));
    const bool certified = eligible && planarClear(position, position, normal, false);
    if (planarEnabled.y && planarWaveClear(certified)) return 1.0;
#endif
    float3 tangent, bitangent;
    if (instanceMask == kAuthoredCaster) {
        tangent = authoredShadowAxes[0];
        bitangent = authoredShadowAxes[1];
    } else {
        emitterFrame(viewVector(direction), tangent, bitangent);
        tangent = sceneVector(tangent);
        bitangent = sceneVector(bitangent);
    }
    rotateSampleFrame(pixel, tangent, bitangent);
    // Vary radius within each equal-area annulus as well as angle. Fixed
    // radii leave concentric outlines from thin occluders in wide penumbrae.
    float radialOffset = frac(0.5 + dot(float2(pixel), float2(0.75487767, 0.56984029))) - 0.5;
    float total = 0;
    float visible = 0;
    [loop]
    for (uint i = 0; i < kShadowSamples; ++i) {
        // Each half covers the disk. Adjacent pixels start in complementary
        // strata, so a narrow penumbra can trigger refinement across the wave.
        // Within a half, alternate rows lead with a different inner and outer
        // pair, and alternate 2x2 blocks swap that pair. The first ray of a
        // 4x4 block and the first two of a 2x2 block each cover all eight.
        uint firstParity = (pixel.x ^ pixel.y) & 1u;
        uint turn = i < 2 ? i ^ (((pixel.x ^ pixel.y) >> 1) & 1u) : i;
        uint lead = i < 4 ? ((turn >> 1) | ((turn & 1u) << 1)) ^ (pixel.y & 1u) : i & 3u;
        uint stratum = instanceMask != kAuthoredCaster ? 2 * lead + (firstParity ^ (i >> 2)) : i;
        float2 disk = kShadowDisk[stratum] * sqrt(1.0 + radialOffset / (float(stratum) + 0.5));
        float3 radial = tangent * disk.x + bitangent * disk.y;
        float3 sampleDirection;
        float sampleEnd = maxDistance;
        if (isPoint) {
            float3 sampleVector = direction * distanceToLight + radial * emitterRadius;
            float sampleDistance = length(sampleVector);
            sampleDirection = sampleVector / sampleDistance;
            // Extend each individual disk sample through the receiver.
            if (reverseProjector) sampleDirection = -sampleDirection;
            else sampleEnd = min(maxDistance, sampleDistance - rayBias);
        } else {
            // Equal-area disk strata map to uniform solid angle on a cap.
            float angularSize = 1.0 - kDirectionalEmitterCos;
            float cosine = 1.0 - angularSize * dot(disk, disk);
            sampleDirection = cosine * direction + sqrt(angularSize * (1.0 + cosine)) * radial;
        }
        float weight = validNormal ? saturate(dot(normal, sampleDirection)) : 1.0;
        if (weight > 0) {
            bool ignored;
            total += weight;
            visible += shadowRayVisibility(position, sampleDirection, rayStart, sampleEnd, instanceMask,
                                           skipOwner, projectCutouts, ignored) * weight;
        }
#ifndef MP6RT_NO_WAVE_OPS
        // Most waves are wholly lit or wholly shadowed. Settle those after
        // the first ray, the leading pair, or the complete first half. The
        // early stops need enough lanes for their rays to span the emitter.
        // A sparse wave, such as a silhouette or a scissor edge, waits.
        uint lanes = WaveActiveCountBits(true);
        if ((i == 3 || (i == 1 && lanes >= 8) || (i == 0 && lanes >= 16)) && instanceMask != kAuthoredCaster) {
            if (WaveActiveAllTrue(total > 0 && visible == total)) return 1;
            if (WaveActiveAllTrue(total > 0 && visible == 0)) return 0;
        }
#endif
    }
    // Keep the authored center-light exposure. Integration changes only
    // visibility, and below-horizon samples cannot shade a grazing receiver.
    return total > 0 ? saturate(visible / total) : 1;
}

float3 offsetRay(float3 position, float3 normal) {
    // Rounding at the depth buffer or receiver hit can put a ray just inside
    // the surface. A grazing ray then hits its own plane well past TMin.
    // Scale the clearance with coordinate precision and cap it below the
    // contact bias. Keep the true receiver position for light attenuation.
    float coord = max(abs(position.x), max(abs(position.y), abs(position.z)));
    float normalOffset = min(0.125 * rayBias, 8e-6 * max(coord, 1.0));
    return position + normalOffset * normal;
}

float directVisibility(float3 position, float3 normal, bool validNormal, uint lightMask, uint casterMask,
                       uint2 pixel, uint skipOwner, out bool focusHit) {
    float3 rayOrigin = validNormal ? offsetRay(position, normal) : position;
    float totalWeight = 0;
    float occludedWeight = 0;
    focusHit = false;
    for (uint i = 0; i < lightCount; ++i) {
        Light light = lights[i];
        if (light.slot >= 8 || (lightMask & (1u << light.slot)) == 0) continue;
        float3 toLight = light.positionOrDirection;
        if (light.isPoint) {
            toLight -= position;
        }
        float distanceToLight = length(toLight);
        if (distanceToLight < 1e-8 || !isfinite(distanceToLight)) {
            continue;
        }
        float3 direction = toLight / distanceToLight;
        float cosine = validNormal ? saturate(dot(normal, direction)) : 1;
        if (cosine <= 1e-5) continue;
        float weight = light.intensity * cosine;
        if (weight <= 0) {
            continue;
        }
        totalWeight += weight;

        bool sampleFocus;
        float visible = emitterVisibility(light.isPoint != 0, rayOrigin, direction, distanceToLight,
                                           normal, validNormal, casterMask, kPositionalEmitterRadius,
                                           pixel, skipOwner, 0, sampleFocus
#ifdef MP6RT_PLANAR_VISIBILITY
                                           , light.slot
#endif
        );
        occludedWeight += weight * (1.0 - visible);
        focusHit = focusHit || sampleFocus;
    }
    return totalWeight > 0 ? 1 - saturate(occludedWeight / totalWeight) : 1;
}

bool findReceiver(float3 rasterPosition, out Receiver receiver, out float3 position, out float3 normal) {
    receiver = (Receiver)0;
    position = rasterPosition;
    normal = 0;

    // A perspective sample lies on a ray through the view-space origin.
    // The position on an orthographic sample's ray differs only along Z.
    float depth = length(rasterPosition);
    if (depth < 1e-5 || !isfinite(depth)) {
        return false;
    }
    float3 direction = abs(inverseProjection[3][2]) > 1e-9 ? rasterPosition / depth : float3(0, 0, -1);
    // Restrict the hardware query to the raster surface. The tolerance
    // permits rounding of interpolated depth and separately transformed HSF vertices.
    float tolerance = clamp(depth * 0.0005, 0.35, 2.0);
    RayDesc ray;
    ray.Origin = scenePoint(rasterPosition - tolerance * direction);
    direction = sceneVector(direction);
    ray.Direction = direction;
    ray.TMin = 0;
    ray.TMax = 2 * tolerance;
    SceneHit hit;
    if (!traceScene(ray, kAnyReceiver, true, hit, true)) {
        return false;
    }

    receiver = receivers[hit.primitiveIndex];
    if (receiver.lightMask == 0 || !all(isfinite(receiver.ambient))) {
        return false;
    }
    position = ray.Origin + hit.distance * direction;
    if (receiver.attenuation & kAuthoredShadowReceiver) {
        return (effects & kEffectAuthoredShadows) != 0;
    }
    float2 bary = hit.bary;
    normal = (1 - bary.x - bary.y) * receiver.cornerNormal0 +
             bary.x * receiver.cornerNormal1 + bary.y * receiver.cornerNormal2;
    float normalLengthSquared = dot(normal, normal);
    if (!(normalLengthSquared > 1e-12) || !isfinite(normalLengthSquared)) {
        return false;
    }
    normal *= rsqrt(normalLengthSquared);
    return true;
}

float lightAttenuation(Light light, float3 direction, float distanceToLight, uint attenuation) {
    if (!light.isPoint || !light.hasAttenuation || attenuation == 0) {
        return 1;
    }
    float cosine = saturate(dot(-direction, light.spotDirection));
    float angular = max(0, dot(light.cosAtten, float3(1, cosine, cosine * cosine)));
    float falloff = dot(light.distAtten, float3(1, distanceToLight, distanceToLight * distanceToLight));
    return falloff > 1e-8 ? angular / falloff : 0;
}

float3 linearRGB(uint packed) {
    return float3(packed & 255u, (packed >> 8) & 255u, (packed >> 16) & 255u) / 255.0;
}

float2 diffuseUV(uint packed) {
    return float2(int(packed << 16) >> 16, int(packed) >> 16) * (1.0 / 1024.0);
}

float3 diffuseTexel(uint first, uint flags, int2 p) {
    int x = (flags & 0x40000000u) ? p.x & 15 : clamp(p.x, 0, 15);
    int y = (flags & 0x80000000u) ? p.y & 15 : clamp(p.y, 0, 15);
    uint4 row = diffuseBlocks[first + y * 4 + (x >> 2)];
    return linearRGB(row[x & 3]);
}

// One prefiltered mip from the actual base texture. Sample at the hit
// barycentrics, including beyond the camera, with the GX wrap modes.
float3 diffuseAlbedo(Receiver surface, float2 bary) {
    float3 tint = linearRGB(surface.diffuse);
    uint index = surface.diffuseMap;
    if (index == 0) return tint;
    if (index > diffuseBlocks[0].x) return 0;
    uint4 record = diffuseBlocks[index];
    uint distance = record.w & 0x3fffffffu;
    if (distance == 0) return tint * linearRGB(record.x); // Constant fallback.
    if (distance < 65 || distance >= index) return 0;
    uint first = index - distance + 1;
    float2 uv = diffuseUV(record.x) * (1.0 - bary.x - bary.y) +
                diffuseUV(record.y) * bary.x + diffuseUV(record.z) * bary.y;
    float2 p = uv * 16.0 - 0.5;
    int2 q = int2(floor(p));
    float2 f = frac(p);
    float3 a = lerp(diffuseTexel(first, record.w, q), diffuseTexel(first, record.w, q + int2(1, 0)), f.x);
    float3 b = lerp(diffuseTexel(first, record.w, q + int2(0, 1)),
                    diffuseTexel(first, record.w, q + int2(1, 1)), f.x);
    return tint * lerp(a, b, f.y);
}

// Metallic-roughness GGX, height-correlated Smith visibility and Schlick
// Fresnel. Factor the BRDF as baseColor * base + sheen. This lets the
// composite use the exact raster texture instead of the ray atlas mip.
struct Brdf {
    float base;
    float sheen;
};

float grazingWeight(float cosine) {
    float t = 1 - saturate(cosine);
    return t * t * t * t * t;
}

float microfacetAlpha(uint material) {
    float roughness = (material & 255u) / 255.0;
    return max(0.025, roughness * roughness);
}

Brdf surfaceBrdf(uint material, float3 normal, float3 view, float3 light) {
    bool metal = (material & kMetal) != 0;
    float nDotV = saturate(dot(normal, view));
    float nDotL = saturate(dot(normal, light));
    float3 h = view + light;
    h *= rsqrt(max(dot(h, h), 1e-12));
    float nDotH = saturate(dot(normal, h));
    float grazing = grazingWeight(dot(h, view));
    float alpha = microfacetAlpha(material);
    float a2 = alpha * alpha;
    // Multiply by pi to match the game's lights. Unit irradiance
    // returns unit radiance on a white Lambertian facing the source.
    float d = 1.0 - nDotH * nDotH * (1.0 - a2);
    float distribution = a2 / (d * d);
    float lambdaV = nDotL * sqrt(nDotV * nDotV * (1 - a2) + a2);
    float lambdaL = nDotV * sqrt(nDotL * nDotL * (1 - a2) + a2);
    float specular = nDotV > 0 ? 0.5 * distribution / max(lambdaV + lambdaL, 1e-6) : 0;
    float fresnel = 0.04 + 0.96 * grazing; // dielectric IOR 1.5
    Brdf response;
    response.base = metal ? specular * (1 - grazing) : 1 - fresnel;
    response.sheen = specular * (metal ? grazing : fresnel);
    return response;
}

float3 physicalSource(float3 color, uint attenuation) {
    float3 amplitude = saturate(color) * ((attenuation & kColorScale2) ? 2.0 : 1.0);
    return amplitude * amplitude;
}

// One-bounce diffuse transport. A cosine-weighted primary sample has pdf
// cos(theta)/pi, cancelling the Lambert BRDF and the receiver cosine. The
// remaining incoming radiance is the *visible* irradiance at the nearest
// secondary surface times that surface's linear diffuse reflectance.
float3 reflectedLight(RayDesc ray, uint skipOwner, float3 environment, bool physical) {
    SceneHit hit;
    if (!traceScene(ray, kAmbientCaster, true, hit, true, skipOwner)) return environment;
    Receiver surface = receivers[hit.primitiveIndex];
    uint slots = surface.diffuse >> 24;
    if (!slots) return 0; // Absorbing geometry still occludes everything behind it.

    float3 normal = (1 - hit.bary.x - hit.bary.y) * surface.cornerNormal0 +
                    hit.bary.x * surface.cornerNormal1 + hit.bary.y * surface.cornerNormal2;
    float n2 = dot(normal, normal);
    if (!(n2 > 1e-12) || !isfinite(n2) || dot(normal, ray.Direction) >= 0) return 0;
    normal *= rsqrt(n2);
    float3 position = ray.Origin + hit.distance * ray.Direction;
    float3 origin = offsetRay(position, normal);
    float3 irradiance = 0;
    float3 albedo = diffuseAlbedo(surface, hit.bary);
    [loop]
    for (uint i = 0; i < lightCount; ++i) {
        Light source = lights[i];
        if (source.slot >= 8 || !(slots & (1u << source.slot)) || !all(isfinite(source.color))) continue;
        float3 toward = source.isPoint ? source.positionOrDirection - position : source.positionOrDirection;
        float distance = length(toward);
        if (!(distance > 1e-8) || !isfinite(distance)) continue;
        float3 direction = toward / distance;
        float cosine = dot(normal, direction);
        if (!(cosine > 0)) continue;
        float exposure = cosine * lightAttenuation(source, direction, distance, kSpotAttenuation);
        if (!(exposure > 0) || !isfinite(exposure)) continue;

        // One connection to the real emitter. No projector shadows, UI,
        // fill lights or baked ambient can become a second light source.
        bool unused;
        float end = source.isPoint ? min(maxDistance, distance - rayBias) : maxDistance;
        float visible = shadowRayVisibility(origin, direction, rayBias, end, kWorldCaster,
                                            surface.attenuation >> kConvexOwnerShift, false, unused);
        if (physical && (surface.pbr & kPbr)) {
            Brdf response = surfaceBrdf(surface.pbr, normal, -ray.Direction, direction);
            // On a projector bit 3 identifies the world-shadow pass.
            uint flags = (surface.attenuation & kAuthoredShadowReceiver) ? 0 : surface.attenuation;
            irradiance += visible * exposure * physicalSource(source.color, flags) *
                          (response.base * albedo + response.sheen);
        } else {
            float3 color = saturate(source.color);
            irradiance += visible * exposure * color * color;
        }
    }
    return physical && (surface.pbr & kPbr) ? saturate(irradiance) : albedo * saturate(irradiance);
}

// Sample the visible GGX normals by projecting a disk onto the stretched
// hemisphere (Heitz 2018). The returned weight is G2(V,L) / G1(V).
float3 reflectionDirection(float3 view, float alpha, float2 disk,
                           out float weight, out float grazing) {
    float3 vh = normalize(float3(view.xy * alpha, view.z));
    float len2 = dot(vh.xy, vh.xy);
    float3 t = len2 > 1e-12 ? float3(-vh.y, vh.x, 0) * rsqrt(len2) : float3(1, 0, 0);
    float3 b = cross(vh, t);
    disk.y = lerp(sqrt(saturate(1.0 - disk.x * disk.x)), disk.y, 0.5 + 0.5 * vh.z);
    float3 nh = t * disk.x + b * disk.y + vh * sqrt(saturate(1.0 - dot(disk, disk)));
    float3 h = normalize(float3(alpha * nh.xy, max(nh.z, 0.0)));
    float3 reflected = reflect(-view, h);
    float nDotV = saturate(view.z), nDotL = saturate(reflected.z);
    float a2 = alpha * alpha;
    float gv = sqrt(nDotV * nDotV * (1 - a2) + a2);
    float gl = sqrt(nDotL * nDotL * (1 - a2) + a2);
    weight = nDotL * (nDotV + gv) / max(nDotL * gv + nDotV * gl, 1e-6);
    grazing = grazingWeight(dot(view, h));
    return reflected;
}

// Eight cosine-weighted diffuse directions and eight visible-normal
// specular directions. Both query off-screen geometry and its actual lights.
// A glossy miss sees the scene's ambient field. Diffuse misses stay black
// because the ambient diffuse term is already applied by the composite.
void physicalBounce(float3 origin, float3 normal, float3 view, uint2 pixel,
                    Receiver surface, float3 environment, out float3 base, out float3 sheen) {
    float3 t, b;
    emitterFrame(viewVector(normal), t, b);
    t = sceneVector(t);
    b = sceneVector(b);
    rotateSampleFrame(pixel, t, b);
    float3 localView = float3(dot(t, view), dot(b, view), dot(normal, view));
    float alpha = microfacetAlpha(surface.pbr);
    bool metal = (surface.pbr & kMetal) != 0;
    uint owner = surface.attenuation >> kConvexOwnerShift;
    float jitter = frac(0.5 + dot(float2(pixel), float2(0.75487767, 0.56984029)));
    float angle = 6.2831853 * frac(dot(float2(pixel), float2(0.3183099, 0.41421356)));
    float sine, cosine;
    sincos(angle, sine, cosine);
    RayDesc ray;
    ray.Origin = origin;
    ray.TMin = rayBias;
    ray.TMax = maxDistance;
    base = 0;
    sheen = 0;
    [loop]
    for (uint i = 0; i < kShadowSamples; ++i) {
        float2 uv = kShadowDisk[i] * sqrt((i + jitter) / (i + 0.5));
        [branch]
        if (!metal) {
            float3 l = uv.x * t + uv.y * b + sqrt(saturate(1.0 - dot(uv, uv))) * normal;
            ray.Direction = l;
            float vDotH = sqrt(saturate(0.5 + 0.5 * dot(l, view)));
            base += 0.96 * (1 - grazingWeight(vDotH)) * reflectedLight(ray, owner, 0, true);
        }
        [branch]
        if (localView.z > 1e-4) {
            float weight, grazing;
            float2 disk = float2(cosine * uv.x - sine * uv.y, sine * uv.x + cosine * uv.y);
            float3 l = reflectionDirection(localView, alpha, disk, weight, grazing);
            if (l.z <= 0) continue;
            ray.Direction = t * l.x + b * l.y + normal * l.z;
            float3 incident = weight * reflectedLight(ray, owner, environment, true);
            if (metal) base += (1 - grazing) * incident;
            sheen += (metal ? grazing : 0.04 + 0.96 * grazing) * incident;
        }
    }
    base /= kShadowSamples;
    sheen /= kShadowSamples;
}

uint packRadiance(float3 radiance) {
    uint3 rgb = uint3(round(15 * sqrt(saturate(radiance))));
    return 0x8000u | (rgb.r << 3) | (rgb.g << 7) | (rgb.b << 11);
}

uint diffuseBounce(float3 origin, float3 normal, uint2 pixel, uint skipOwner) {
    float3 tangent, bitangent;
    emitterFrame(viewVector(normal), tangent, bitangent);
    tangent = sceneVector(tangent);
    bitangent = sceneVector(bitangent);
    rotateSampleFrame(pixel, tangent, bitangent);
    // Stratify the projected disk's area and vary the azimuth between
    // pixels. No frame counter or history, even for interpolated poses.
    float jitter = frac(0.5 + dot(float2(pixel), float2(0.75487767, 0.56984029)));
    RayDesc ray;
    ray.Origin = origin;
    ray.TMin = rayBias;
    ray.TMax = maxDistance;
    float3 bounce = 0;
    [loop]
    for (uint i = 0; i < kShadowSamples; ++i) {
        float radius2 = (i + jitter) / kShadowSamples;
        float2 uv = kShadowDisk[i] * sqrt((i + jitter) / (i + 0.5));
        ray.Direction = uv.x * tangent + uv.y * bitangent + sqrt(1 - radius2) * normal;
        bounce += reflectedLight(ray, skipOwner, 0, false);
    }

    // The role uses the low three bits of A. Flag even valid black samples
    // so the spatial filter counts misses. Encode sqrt for dim-light precision.
    return packRadiance(bounce / kShadowSamples);
}

bool outsideProjectorCasters(float3 position, float3 projected, float radius, bool reverseProjector) {
    if (projectorCasterMinDepth < 0) return true;
    if (!(projectorCasterMinDepth > 0) || !(radius >= 0) || !isfinite(radius)) return false;

    // Include floating-point error in ray setup and the receiver transform.
    float cameraExtent = max(abs(position.x), max(abs(position.y), abs(position.z)));
    float receiverPad = projectorCoordinatePad + 2e-5 * (cameraExtent + radius);
    float depth = -projected.z;
    float blockerDepth = projectorCasterMinDepth - receiverPad;
    float3 emitter = radius * projectorEmitterAxisStretch + receiverPad;
    if (!(blockerDepth > 0) || !(depth > emitter.z + receiverPad)) return false;
    if (!reverseProjector && depth + receiverPad < blockerDepth) return true;

    float2 receiverSlope = projected.xy / depth;
    // At blocker depth z, the fraction t along a sample ray is
    // (depth-z)/(depth-emitterZ). Its slope changes from the receiver's
    // by t*(emitterXY-receiverSlope*emitterZ)/z.
    float fraction = saturate((depth + receiverPad - blockerDepth) / (depth - emitter.z - receiverPad));
    float2 casterError = receiverPad * (1 + max(abs(projectorCasterSlopes.xy), abs(projectorCasterSlopes.zw)));
    float2 expansion = (fraction * (emitter.xy + abs(receiverSlope) * emitter.z) + casterError) / blockerDepth;
    // For z >= depth the sampled segment runs away from the projector.
    // abs(t)/z = (1 - depth/z)/(depth-emitterZ) <= 1/(depth-emitterZ).
    if (reverseProjector)
        expansion = (emitter.xy + abs(receiverSlope) * emitter.z) / (depth - emitter.z - receiverPad)
                  + casterError / blockerDepth;
    expansion += receiverPad * (1 + abs(receiverSlope)) / (depth - receiverPad);
    return any(receiverSlope < projectorCasterSlopes.xy - expansion) ||
           any(receiverSlope > projectorCasterSlopes.zw + expansion);
}

// A broad light just above and left of each camera reaches under a brim.
// Keep contours darker, including in a view sharing another camera's TLAS.
float characterWrap(float3 normal) {
    float cosine = dot(viewVector(normal), float3(-0.28, 0.20, 0.94));
    return saturate((cosine + 0.35) / 1.35);
}

// Match the strongest available stage light in each channel. Reserve the
// fill for missing diffuse energy so a well-lit cheek keeps its highlights.
// The quadratic rolls off smoothly and stays monotone at full strength.
float3 characterFill(float3 lit, float3 source, float wrap) {
    float3 missing = saturate(1.0 - lit / max(source, 1e-6));
    return 0.50 * wrap * source * missing * missing;
}

uint4 directLighting(float3 rasterPosition, uint2 pixel, uint decalType,
                     out bool focusHit, inout float4 visibilitySample, out uint projectedFlags) {
    focusHit = false;
    projectedFlags = 0;
    Receiver receiver;
    float3 position, normal;
    bool contactDecal = decalType != 0;
    if (decalType == kRaisedSpace) {
        // MasuDraw submits textured quads outside the HSF ray scene.
        // Reconstruct the visible quad, including its alpha-tested rim,
        // and use the board's directional light for visibility alone.
        float3 dx = surfaceDerivative(int2(pixel), int2(1, 0), rasterPosition);
        float3 dy = surfaceDerivative(int2(pixel), int2(0, 1), rasterPosition);
        float3 n = cross(dy, dx);
        float lengthSq = dot(n, n);
        if (!(lengthSq > 1e-20) || !isfinite(lengthSq) || lightCount != 1) return 0;
        normal = sceneVector(n * rsqrt(lengthSq));
        position = scenePoint(rasterPosition);
        receiver = (Receiver)0;
        receiver.lightMask = 1u << lights[0].slot;
        receiver.attenuation = kShadowOnlyReceiver;
    } else if (!findReceiver(rasterPosition, receiver, position, normal)) {
        return 0;
    }
    if (receiver.attenuation & kAuthoredShadowReceiver) {
        projectedFlags = receiver.attenuation;
        uint role = receiver.ambient.y > 0 ? kAuthoredUiCoverage : kAuthoredWorldCoverage;
        // G identifies the raster input even outside the projector.
        // 1 is a raised decal, 2 a retained contact on a choice pad.
        uint surface = 0;
        if (role == kAuthoredWorldCoverage)
            surface = contactDecal ? 1 : ((projectedFlags & kProjectedContact) ? 2 : 0);
        uint worldLightMask = role == kAuthoredWorldCoverage &&
            (receiver.attenuation & kProjectedWorldShadow) ? receiver.lightMask : 0;
        float opacity = saturate(receiver.ambient.x);
        bool filter = (effects & kEffectSoftShadows) || (projectedFlags & kProjectedEdgeAA);
        uint filterOpacity = filter && !focusCasterId ? uint(round(opacity * 255)) : 0;
        // A negative value extends the projector ray behind a raised
        // receiver. Preserve its slope and leave the world light at the surface.
        if (receiver.ambient.y < 0)
            position += receiver.ambient.y * normalize(authoredShadowPosition - position);
        float3 toLight = authoredShadowPosition - position;
        float3 projected = mul(authoredShadowAxes, -toLight);
        float distanceToLight = length(toLight);
        if (!(projected.z < 0) || any(abs(projected.xy) > -projected.z * authoredShadowFrustum.xy) ||
            !(distanceToLight > rayBias) || !isfinite(distanceToLight))
            return uint4(worldLightMask ? filterOpacity : 0, surface, worldLightMask, role);

        // Size a disk fixed in the projector plane at the scene's aim distance.
        // GX projection has no diffuse or attenuation term.
        float aimDistance = receiver.ambient.z > 0 ? receiver.ambient.z : -projected.z;
        float radius = aimDistance * (role == kAuthoredUiCoverage ? kUiProjectorSlope : kWorldProjectorSlope);
        float visible = 1.0;
        float boundRadius = (effects & kEffectSoftShadows) ? radius : 0;
        bool reverseProjector = (receiver.attenuation & kProjectedReverse) != 0;
        [branch]
        if (!outsideProjectorCasters(position, projected, boundRadius, reverseProjector)) {
            visible = emitterVisibility(true, position, toLight / distanceToLight, distanceToLight,
                                        0, false, kAuthoredCaster, radius, pixel, 0, projectedFlags, focusHit
#ifdef MP6RT_PLANAR_VISIBILITY
                                        , 8
#endif
            );
        }
        visibilitySample.r = lerp(1.0, visible, opacity);
        return uint4(filterOpacity, surface, worldLightMask, role);
    }
    float3 rayOrigin = offsetRay(position, normal);
    bool shadowOnly = contactDecal || (receiver.attenuation & kShadowOnlyReceiver);
    bool physical = !shadowOnly && (receiver.pbr & kPbr) && (effects & kEffectGi) &&
                    !(effects & kEffectShadows) && !focusCasterId;
    float3 view = sceneVector(abs(inverseProjection[3][2]) > 1e-9 ? -normalize(rasterPosition) : float3(0, 0, 1));
    float3 physicalBase = 0, physicalSheen = 0;
    float3 unoccludedDirect = 0;
    float3 visibleDirect = 0;
    bool actor = (receiver.attenuation & kCharacterFill) && !contactDecal &&
                 !(effects & kEffectShadows) && !focusCasterId;
    float3 fillSource = 0;
    bool validLight = false;
    for (uint i = 0; i < lightCount; ++i) {
        Light light = lights[i];
        if (light.slot >= 8 || (receiver.lightMask & (1u << light.slot)) == 0 ||
            !all(isfinite(light.color)) || !any(light.color > 0)) {
            continue;
        }
        validLight = true;
        float3 toLight = light.isPoint ? light.positionOrDirection - position : light.positionOrDirection;
        float distanceToLight = length(toLight);
        if (!(distanceToLight > 1e-8) || !isfinite(distanceToLight)) {
            continue;
        }
        float3 direction = toLight / distanceToLight;
        // A tangent light can change sign after transformation. Dividing
        // by that tiny contribution would darken the entire baked color.
        float cosine = saturate(dot(normal, direction));
        if (shadowOnly && cosine <= 1e-5) continue;
        float falloff = lightAttenuation(light, direction, distanceToLight, receiver.attenuation & kSpotAttenuation);
        // Measure the source before N.L and visibility. A backlight can
        // still provide fill, but a disabled or out-of-cone light cannot.
        if (actor && !shadowOnly && isfinite(falloff)) {
            fillSource = max(fillSource, saturate(light.color * saturate(falloff)));
        }
        float exposure = cosine * falloff;
        if (!(exposure > 0) || !isfinite(exposure)) {
            continue;
        }
        float3 contribution = exposure * saturate(light.color);
        unoccludedDirect += contribution;
        float3 baseContribution = 0, sheenContribution = 0;
        [branch]
        if (physical) {
            Brdf response = surfaceBrdf(receiver.pbr, normal, view, direction);
            float3 energy = exposure * physicalSource(light.color, receiver.attenuation);
            baseContribution = response.base * energy;
            sheenContribution = response.sheen * energy;
        }
        if (receiver.attenuation & (1u << (kFillShift + light.slot))) {
            physicalBase += baseContribution;
            physicalSheen += sheenContribution;
            visibleDirect += contribution;
            continue;
        }
        bool sampleFocus;
        // The floor already has a contact sprite. Trees and rails still
        // shade it, and the moving object still casts on other surfaces.
        uint casterMask = (receiver.attenuation & kNativeContactReceiver) ? kWorldOnlyCaster : kWorldCaster;
        float visible = emitterVisibility(light.isPoint != 0, rayOrigin, direction, distanceToLight,
                                           normal, true, casterMask, kPositionalEmitterRadius,
                                           pixel, receiver.attenuation >> kConvexOwnerShift, 0, sampleFocus
#ifdef MP6RT_PLANAR_VISIBILITY
                                           , light.slot
#endif
        );
        physicalBase += baseContribution * visible;
        physicalSheen += sheenContribution * visible;
        visibleDirect += contribution * visible;
        focusHit = focusHit || sampleFocus;
    }
    if (!validLight) {
        return 0;
    }
    if (shadowOnly) {
        const float3 luminanceWeights = float3(0.2126, 0.7152, 0.0722);
        float directWeight = dot(unoccludedDirect, luminanceWeights);
        if (directWeight > 1e-8) {
            visibilitySample.r = saturate(dot(visibleDirect, luminanceWeights) / directWeight);
            // Baked eyes and other GX highlights already contain their
            // lighting. Only soften the extra shadow laid over that paint.
            if (actor) visibilitySample.r = lerp(visibilitySample.r, 1.0, 0.65 * characterWrap(normal));
        }
        uint lightMask = (effects & kEffectSoftShadows) && !focusCasterId ? receiver.lightMask : 0;
        // The backing surface supplies visibility. The decal keeps its GX color.
        return uint4(lightMask, contactDecal ? 1 : 0, 0, kShadowOnlyCoverage);
    }
    [branch]
    if (physical) {
        bool metal = (receiver.pbr & kMetal) != 0;
        float3 ambient = physicalSource(receiver.ambient, receiver.attenuation);
        if (actor && !metal) {
            float3 source = saturate(physicalSource(fillSource, receiver.attenuation));
            physicalBase += characterFill(physicalBase + 0.96 * ambient, source, characterWrap(normal));
        }
        float3 indirect, sheen;
        physicalBounce(rayOrigin, normal, view, pixel, receiver, ambient, indirect, sheen);
        // A physical pixel reuses the unoccluded GX guide for the additive
        // lobe. Blue remains AO. The low byte holds the direct coefficient,
        // compressed into [0,1) for bright metallic highlights.
        visibilitySample.rga = sqrt(saturate(physicalSheen + sheen));
        float3 packed = sqrt(physicalBase / (1.0 + physicalBase));
        uint3 direct = min(uint3(round(255 * packed)), 254u);
        uint3 ambientBase = metal ? 0 : uint3(round(255 * sqrt(saturate(0.96 * ambient))));
        // PBR always has indirect light data. Reuse its validity bit for
        // the convex owner's MSAA coverage in the final composite.
        uint bounce = packRadiance(indirect);
        if ((receiver.attenuation >> kConvexOwnerShift) == 0) bounce &= 0x7fffu;
        return uint4(direct | (ambientBase << 8),
                     bounce | (metal ? kMetalCoverage : kDielectricCoverage));
    }
    // GX clamps the combined ambient and direct contribution. Apply ray
    // visibility to the direct portion of that unoccluded result so another
    // bright light cannot hide a blocked light by filling the same headroom.
    float3 ambient = saturate(receiver.ambient);
    float3 base = min(unoccludedDirect, 1 - ambient);
    float3 direct = base * (visibleDirect / max(unoccludedDirect, 1e-8));
    if (actor) {
        // GX stores amplitudes before the optional 2x combiner stage.
        // Work in linear light like the physical path, then repack both
        // guides so the soft-shadow filter can never remove the fill.
        float3 ceiling = min(fillSource, (receiver.attenuation & kColorScale2) ? 0.5 : 1.0);
        float3 lit = direct + ambient;
        float3 fill = characterFill(lit * lit, ceiling * ceiling, characterWrap(normal));
        direct += sqrt(lit * lit + fill) - lit;
        base = max(base, direct);
    }
    if (!(effects & kEffectShadows) && !focusCasterId) {
        // Send the unshadowed direct light alongside the existing shaded RGB.
        // B belongs to AO. Alpha byte 255 identifies samples without this guide.
        visibilitySample.rga = float3(base.rg, base.b * (254.0 / 255.0));
    }
    uint3 packedDirect = uint3(round(direct * 255));
    uint3 packedAmbient = uint3(round(ambient * 255));
    // Keep both channels unscaled. The composite applies the GX combiner
    // to direct and ambient only, then adds the independent linear bounce.
    uint role = (receiver.attenuation & kColorScale2) ? kRelitScale2Coverage : kRelitCoverage;
    [branch]
    if (effects & kEffectGi) {
        role |= diffuseBounce(rayOrigin, normal, pixel, receiver.attenuation >> kConvexOwnerShift);
    }
    return uint4(packedDirect | (packedAmbient << 8), role);
}

// Cosine-weighted hemisphere from Hammersley points. Radii are centered in
// eight strata and azimuths follow the three-bit radical inverse.
static const float3 kAoDirections[8] = {
    float3( 0.25000000,  0.00000000, 0.96824584),
    float3(-0.43301270,  0.00000000, 0.90138782),
    float3( 0.00000000,  0.55901699, 0.82915620),
    float3( 0.00000000, -0.66143783, 0.75000000),
    float3( 0.53033009,  0.53033009, 0.66143783),
    float3(-0.58630197, -0.58630197, 0.55901699),
    float3(-0.63737744,  0.63737744, 0.43301270),
    float3( 0.68465320, -0.68465320, 0.25000000),
};

float ambientVisibility(float3 position, float3 normal, uint2 pixel) {
#ifdef MP6RT_PLANAR_VISIBILITY
    const bool certified = planarEnabled.x && planarClear(position, position + aoBias * normal, normal, true);
    if (planarEnabled.x && planarWaveClear(certified)) return 1.0;
#endif
    float3 viewNormal = viewVector(normal);
    float3 axis = abs(viewNormal.x) < 0.9 ? float3(1, 0, 0) : float3(0, 1, 0);
    float3 tangent = sceneVector(normalize(axis - dot(axis, viewNormal) * viewNormal));
    float3 bitangent = cross(normal, tangent);

    rotateSampleFrame(pixel, tangent, bitangent);

    RayDesc ray;
    ray.Origin = position + aoBias * normal;
    ray.TMin = min(0.0001, 0.25 * aoRadius);
    ray.TMax = aoRadius;

    float occlusion = 0;
    [loop]
    for (uint i = 0; i < 8; ++i) {
        uint sampleIndex = i;
#ifndef MP6RT_NO_WAVE_OPS
        // Interleave complementary near and grazing rays across the image.
        // Each pixel retains the original eight directions wherever the wave
        // finds contact. Small, isolated fragments always get the full set.
        // Alternate rows lead with a different near and grazing pair, and
        // alternate 2x2 blocks swap that pair. The first ray of a 4x4 block
        // and the first two of a 2x2 block each cover all eight.
        uint turn = i < 2 ? i ^ (((pixel.x ^ pixel.y) >> 1) & 1u) : i;
        uint order = i < 4 ? ((turn & 1u) ? 3u - (turn >> 1) : (turn >> 1)) ^ (pixel.y & 1u) : i & 3u;
        uint parity = ((pixel.x ^ pixel.y) & 1u) ^ ((order >> 1) & 1u);
        sampleIndex = 2u * order + (parity ^ (i >> 2));
#endif
        float3 sampleDirection = kAoDirections[sampleIndex];
        ray.Direction = sampleDirection.x * tangent + sampleDirection.y * bitangent +
                        sampleDirection.z * normal;
        SceneHit hit;
        if (traceScene(ray, kAmbientCaster, true, hit)) {
            float proximity = saturate(1 - hit.distance / aoRadius);
            occlusion += proximity * proximity;
        }
#ifndef MP6RT_NO_WAVE_OPS
        if (i < 4 && i != 2 && WaveActiveAllTrue(occlusion == 0) && WaveActiveCountBits(true) >= 16) return 1.0;
#endif
    }
    return 1 - saturate(occlusion / 8);
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID) {
    uint2 pixel = dispatchOrigin + thread.xy;
    if (any(pixel >= outputSize)) {
        return;
    }
    float3 position;
    uint decalType;
    if (!loadViewPosition(int2(pixel), position, decalType)) {
        visibility[pixel] = kUnoccluded;
        if (effects & kEffectLighting) {
            lighting[pixel] = 0;
        }
        return;
    }

    float4 result = kUnoccluded;
    bool receiverFocus = false;
    uint projectedFlags = 0;
    uint4 light = 0;
    if (effects & kEffectLighting) {
        light = directLighting(position, pixel, decalType, receiverFocus, result, projectedFlags);
        lighting[pixel] = light;
        light.a &= 7u; // Strip optional GI before interpreting receiver roles.
    }
    uint worldLightMask = light.a == kAuthoredWorldCoverage ? light.b : 0;
    if (light.a != kAuthoredUiCoverage && ((effects & (kEffectShadows | kEffectAo)) || worldLightMask)) {
        float3 dx = surfaceDerivative(int2(pixel), int2(1, 0), position);
        float3 dy = surfaceDerivative(int2(pixel), int2(0, 1), position);
        float3 normal = cross(dy, dx);
        float normalLengthSquared = dot(normal, normal);
        bool validNormal = normalLengthSquared > 1e-20 && isfinite(normalLengthSquared);
        if (validNormal) {
            normal *= rsqrt(normalLengthSquared);
        }
        // Lights and geometry are in scene space.
        position = scenePoint(position);
        normal = sceneVector(normal);
        if ((effects & kEffectShadows) || worldLightMask) {
            bool focusHit;
            // On a projected receiver each authored caster already has its
            // gameplay shadow. A second light would draw a displaced copy.
            // Use one caster set across the entire receiver to avoid a
            // seam at the edge of the moving projector.
            uint casterMask = worldLightMask ? kWorldOnlyCaster : kWorldCaster;
            // The independent light on a projected surface must use the
            // same smooth-facet exclusion as regular lighting.
            float raw = directVisibility(position, normal, validNormal, worldLightMask ? worldLightMask : 255u,
                                         casterMask, pixel, projectedFlags >> kConvexOwnerShift, focusHit);
            if (worldLightMask) {
                // Snow reflects enough light to distinguish the board from
                // the lift's shadow. Fill only the independent world light.
                if (projectedFlags & kProjectedFill) raw = lerp(0.5, 1.0, raw);
                // Normally either occluder can block the same light. For
                // a translucent warning crossing independent scenery shade,
                // let it attenuate the remaining light even at night.
                result.r = (projectedFlags & kProjectedOverShade) ? result.r * raw : min(result.r, raw);
            } else if (light.a != kShadowOnlyCoverage && light.a != kAuthoredWorldCoverage) {
                result.r = raw;
            }
            // In lighting mode only the receiver's own query and the
            // secondary light mask affect the composed shadow.
            if (!(effects & kEffectLighting) || worldLightMask) result.g = focusHit ? 1 : 0;
        }
        if ((effects & kEffectAo) && validNormal) {
            result.b = ambientVisibility(position, normal, pixel);
        }
    }
    result.g = max(result.g, receiverFocus ? 1 : 0);
    visibility[pixel] = result;
}
