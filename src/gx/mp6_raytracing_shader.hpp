#pragma once

namespace mp6::rt {
constexpr char kFullscreenVertex[] = R"wgsl(
fn fullscreen_position(index: u32) -> vec4f {
    return vec4f(vec2f(f32((index << 1u) & 2u), f32(index & 2u)) * 2.0 - 1.0, 0.0, 1.0);
}
@vertex fn vs_main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {
    return fullscreen_position(index);
}
)wgsl";

constexpr char kCompositeVertex[] = R"wgsl(
struct CompositeVertex {
    @builtin(position) position: vec4f,
    @location(0) @interpolate(flat) samples: u32,
}
@vertex fn vs_composite(@builtin(vertex_index) index: u32,
                        @builtin(instance_index) part: u32) -> CompositeVertex {
    // Instances 3 and 4 both keep all four coverage bits. Their upper
    // bits select separate groups of receivers in the lighting shader.
    if (part >= 3u) { return CompositeVertex(fullscreen_position(index), 15u | ((part - 2u) << 4u)); }
    // Instance 0 covers the pixel. Instances 1 and 2 cover complementary pairs.
    let samples = select(15u, select(5u, 10u, part == 2u), part != 0u);
    return CompositeVertex(fullscreen_position(index), samples);
}
)wgsl";

constexpr char kProjectedReceiverCoverage[] = R"wgsl(
fn projected_fog_tint(alpha: f32) -> bool {
    return round(alpha * 255.0) == 192.0;
}

fn projected_receiver_covered(alpha: f32) -> bool {
    return alpha >= 0.999 || projected_fog_tint(alpha);
}
)wgsl";

// The foreground RGB has the same premultiplied blending contract as AO.
// Water and skies own alpha 1; protected character receivers own alpha 0.25.
constexpr char kComposite[] = R"wgsl(
@group(0) @binding(0) var visibility: texture_2d<f32>;
@group(0) @binding(1) var foreground: texture_2d<f32>;

fn load_foreground(at: vec2i) -> vec4f {
    return textureLoad(foreground, min(at, vec2i(textureDimensions(foreground)) - 1), 0);
}

fn apply_ambient(cover: vec4f, ambient: f32) -> vec4f {
    if (cover.a > 0.0) { return vec4f(0, 0, 0, 1); }
    let transmission = mix(0.659, 1.0, ambient);
    return vec4f(cover.rgb * (1.0 - transmission), transmission);
}

@fragment fn fs_debug(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    let hit = textureLoad(visibility, vec2i(pixel.xy), 0).g;
    return vec4f(vec3f(1.0, 0.0, 1.0) * hit, 1.0 - hit);
}
)wgsl";

// The helper traces from sample zero. At an MSAA silhouette the other
// samples may belong to another surface. Preserve their raster color.
// Raw perspective depth is affine across a triangle. Opposite samples
// have the same midpoint, even on a steep slope. Two separate planes
// covering two samples each can also satisfy that test.
constexpr char kSampleCoverage[] = R"wgsl(
fn matching_samples(depths: vec4f, clear: f32) -> u32 {
    let first = depths.x;
    if (first == clear) { return 0u; }
    let dz = depths.yzw - vec3f(first);
    let distance = abs(first - clear);
    // Scale the 0.25% band with depth, with a small floor to allow
    // for depth rounding near the far plane.
    let tolerance = max(0.00000024, distance * 0.0025);
    let visible = depths.yzw != vec3f(clear);
    let same = visible & (abs(dz) <= vec3f(tolerance));
    if (all(same)) { return 15u; }
    let mask = 1u | dot(select(vec3u(0u), vec3u(2u, 4u, 8u), same), vec3u(1u));
    // D3D standard 4x pattern has opposite pairs (0,3) and (1,2).
    let planar = abs((dz.x + dz.y) - dz.z) <= max(0.00000024, distance * 0.000001);
    // A step has one sample close to the first and two much farther
    // away. Do not merge two nearly parallel surfaces at the scanner rim.
    let nearest = min(min(abs(dz.x), abs(dz.y)), abs(dz.z));
    let farthest = max(max(abs(dz.x), abs(dz.y)), abs(dz.z));
    let split = countOneBits(mask) == 2u && nearest * 32.0 < farthest;
    return select(mask, 15u, planar && !split && all(visible));
}

// Store an additional coverage bit for tagged convex surfaces. Adjacent
// faces on a smooth ball share shading normals but differ in slope, so
// the single-plane test above leaves thin strips of unlit raster color.
// Keep steps, sky and large depth changes on the original coverage path.
fn convex_coverage(depths: vec4f, clear: f32, mask: u32) -> u32 {
    if (mask == 15u || any(depths == vec4f(clear))) { return mask; }
    let dz = abs(depths.yzw - vec3f(depths.x));
    let span = max(max(dz.x, dz.y), dz.z);
    if (span > 0.025 * abs(depths.x - clear)) { return mask; }
    // Two tight clusters indicate separate planes, including 3:1 edges.
    let lo = min(min(depths.x, depths.y), min(depths.z, depths.w));
    let hi = max(max(depths.x, depths.y), max(depths.z, depths.w));
    let distance = min(depths - vec4f(lo), vec4f(hi) - depths);
    if (all(distance <= vec4f((hi - lo) / 16.0))) { return mask; }
    return mask | 128u;
}
)wgsl";
constexpr char kDepthWithCoverage[] = R"wgsl(
struct SampleDepth {
    @location(0) depth: f32,
    @location(1) coverage: u32,
};
@fragment fn fs_depth_4x(@builtin(position) pixel: vec4f) -> SampleDepth {
    let at = vec2i(pixel.xy);
    let first = textureLoad(sceneDepth, at, 0);
    let depth = receiver_depth(pixel, first);
    if (depth == p.clearDepth) { return SampleDepth(depth, 0u); }
    let z = vec4f(first, textureLoad(sceneDepth, at, 1),
                  textureLoad(sceneDepth, at, 2), textureLoad(sceneDepth, at, 3));
    let mask = matching_samples(z, p.clearDepth);
    if ((p.flags & 32u) == 0u) { return SampleDepth(depth, mask); }
    return SampleDepth(depth, convex_coverage(z, p.clearDepth, mask));
}
)wgsl";
constexpr char kMaskedComposite[] = R"wgsl(
@group(0) @binding(7) var sampleCoverage: texture_2d<u32>;
struct CompositeOutput {
    @location(0) color: vec4f,
    @builtin(sample_mask) samples: u32,
};
fn composite_output(at: vec2i, samples: u32, color: vec4f) -> CompositeOutput {
    let mask = textureLoad(sampleCoverage, at, 0).r;
    let smoothSurface = (samples & mask & 128u) != 0u;
    return CompositeOutput(color, (samples & 15u) & select(mask, 15u, smoothSurface));
}
)wgsl";
constexpr char kPlainComposite[] = R"wgsl(
struct CompositeOutput {
    @location(0) color: vec4f,
};
fn composite_output(at: vec2i, samples: u32, color: vec4f) -> CompositeOutput {
    return CompositeOutput(color);
}
)wgsl";

constexpr char kCompositeReceiverDepth[] = R"wgsl(
const filter_soft_shadows = 1u;
const preserve_additive_light = 2u;
const msaa4 = 4u;
const white_highlights = 8u;
const pad_glow = 16u;
const impact_flash = 32u;
const character_layer = 64u;
const character_layer_over_marker = 128u;

struct CompositeParams {
    viewport: vec4f,
    projection: vec4f, // tan half-FOV in X/Y, followed by subpixel X/Y offset
    depthRange: vec3f, // clear depth, viewport minimum, inverse viewport range
    flags: u32,
    inverseDepth: vec4f, // clip Z scale and constant of inverse projection
    fogColor: vec4f,
    fogAbc: vec3f,
    fogType: u32,
    shadowTint: vec4f,
    rect: vec4i, // the camera's first and one-past-last pixel
};
@group(0) @binding(2) var preparedDepth: texture_2d<f32>;
@group(0) @binding(3) var<uniform> camera: CompositeParams;

// The single-sample foreground can see all of a white sparkle or
// the last bright row of a grille. Its value may exceed the color
// already blended into the other three samples. Leave the ambient
// term alone at that edge. Direct shadows still use the receiver.
fn keep_raster_highlight(at: vec2i, cover: vec4f) -> bool {
    let required = msaa4 | white_highlights;
    if ((camera.flags & required) != required || cover.a != 0.0 ||
        cover.r <= 0.0 || any(cover.rgb != cover.rrr)) { return false; }
    if (cover.r >= 1.0) { return true; }
    return glow_falloff(at, cover.rgb);
}

fn glow_falloff(at: vec2i, color: vec3f) -> bool {
    let high = min(at + vec2i(1), camera.rect.zw - 1);
    let low = max(at - vec2i(1), camera.rect.xy);
    let upper = load_foreground(vec2i(at.x, low.y));
    let lower = load_foreground(vec2i(at.x, high.y));
    let left = load_foreground(vec2i(low.x, at.y));
    let right = load_foreground(vec2i(high.x, at.y));
    // The glow can taper out over a texel on a character or board space.
    let halfLight = 0.5 * color;
    return all(upper.rgb < halfLight) || all(lower.rgb < halfLight) ||
           all(left.rgb < halfLight) || all(right.rgb < halfLight);
}

// Sample zero lies above and left of center. At a sparkle or panel
// edge it can see the full light even when only part of the pixel is lit.
// Keep the raster blend at the tip. AO alone also checks adjacent
// coverage and steep drops in the light. Use those checks for the
// launch lights too when direct lighting is active.
fn additive_edge(at: vec2i, color: vec3f, checkNeighbors: bool) -> bool {
    let high = min(at + vec2i(1), camera.rect.zw - 1);
    let below = load_foreground(vec2i(at.x, high.y));
    let right = load_foreground(vec2i(high.x, at.y));
    if (checkNeighbors && (below.a > 0.0 || right.a > 0.0 ||
                        any(color > 2.0 * max(below.rgb, right.rgb)))) {
        return true;
    }
    let left = max(at.x - 1, camera.rect.x);
    return all(below.rgb == vec3f(0.0)) &&
           (all(right.rgb == vec3f(0.0)) ||
            all(load_foreground(vec2i(left, at.y)).rgb == vec3f(0.0)));
}
)wgsl";

constexpr char kVisibilityFilter[] = R"wgsl(
fn receiver_at_depth(at: vec2i, extent: vec2i, rawDepth: f32) -> vec3f {
    if (any(at < vec2i(0)) || any(at >= extent)) { return vec3f(0.0); }
    // The depth target holds every camera of the frame. A tap outside this
    // camera's rect is another camera's surface, not a neighbor of this one.
    if (any(at < camera.rect.xy) || any(at >= camera.rect.zw)) { return vec3f(0.0); }
    let d = abs(rawDepth);
    if (d == camera.depthRange.x) { return vec3f(0.0); }
    let ndcZ = (d - camera.depthRange.y) * camera.depthRange.z;
    let depth = 1.0 / dot(camera.inverseDepth.xy, vec2f(ndcZ, 1.0));
    let uv = (vec2f(at) + 0.5 + camera.projection.zw - camera.viewport.xy) / camera.viewport.zw;
    let ndc = uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0);
    return vec3f(ndc * camera.projection.xy * depth, -depth);
}

fn receiver(at: vec2i) -> vec3f {
    return receiver_at_depth(at, vec2i(textureDimensions(preparedDepth)), textureLoad(preparedDepth, at, 0).r);
}

fn derivative(center: vec3f, a: vec3f, b: vec3f) -> vec3f {
    if (a.z < 0.0 && (b.z >= 0.0 || abs(center.z - a.z) <= abs(center.z - b.z))) {
        return center - a;
    }
    return select(vec3f(0.0), b - center, b.z < 0.0);
}

const disk = array(
    vec2i(-1, 0), vec2i(1, 0), vec2i(0, -1), vec2i(0, 1),
    vec2i(-1, -1), vec2i(1, -1), vec2i(-1, 1), vec2i(1, 1),
    vec2i(-2, 0), vec2i(2, 0), vec2i(0, -2), vec2i(0, 2)
);

@group(0) @binding(6) var diskSampler: sampler;

struct GatheredDisk {
    west: vec4f,
    north: vec4f,
    south: vec4f,
    east: vec4f,
};

// Integer texel edges select a 2x2 block with its upper-left at at - (1, 1).
// These four gather offsets cover the twelve disk taps plus four unused corners.
fn gather_red_disk(tex: texture_2d<f32>, at: vec2i) -> GatheredDisk {
    let uv = vec2f(at) / vec2f(textureDimensions(tex));
    return GatheredDisk(
        textureGather(0, tex, diskSampler, uv, vec2i(-1, 1)),
        textureGather(0, tex, diskSampler, uv, vec2i(0, -1)),
        textureGather(0, tex, diskSampler, uv, vec2i(1, 2)),
        textureGather(0, tex, diskSampler, uv, vec2i(2, 0))
    );
}

fn gather_ambient_disk(at: vec2i) -> GatheredDisk {
    let uv = vec2f(at) / vec2f(textureDimensions(visibility));
    return GatheredDisk(
        textureGather(2, visibility, diskSampler, uv, vec2i(-1, 1)),
        textureGather(2, visibility, diskSampler, uv, vec2i(0, -1)),
        textureGather(2, visibility, diskSampler, uv, vec2i(1, 2)),
        textureGather(2, visibility, diskSampler, uv, vec2i(2, 0))
    );
}

fn disk_varies(taps: GatheredDisk, center: f32) -> bool {
    let same = vec3f(center);
    return any(taps.west.yzw != same) || any(taps.north.xyz != same) ||
           any(taps.south.xzw != same) || any(taps.east.xyw != same);
}

fn disk_values(taps: GatheredDisk) -> array<f32, 12> {
    // textureGather orders texels lower-left, lower-right, upper-right, upper-left.
    // Reassemble the original disk order for the weight and accumulation loops.
    return array(
        taps.west.z, taps.east.x, taps.north.y, taps.south.w,
        taps.north.x, taps.east.w, taps.west.y, taps.south.z,
        taps.west.w, taps.east.y, taps.north.z, taps.south.x
    );
}

struct VisibilityGuide {
    normal: vec3f,
    planeTolerance: f32,
    depthTolerance: f32,
    depthExtent: vec2i,
    depths: array<f32, 12>,
    contact: f32,
};

fn visibility_guide(at: vec2i, center: vec3f) -> VisibilityGuide {
    let extent = vec2i(textureDimensions(preparedDepth));
    let depths = disk_values(gather_red_disk(preparedDepth, at));
    let left = receiver_at_depth(at + disk[0], extent, depths[0]);
    let right = receiver_at_depth(at + disk[1], extent, depths[1]);
    let above = receiver_at_depth(at + disk[2], extent, depths[2]);
    let below = receiver_at_depth(at + disk[3], extent, depths[3]);
    let dx = derivative(center, left, right);
    let dy = derivative(center, above, below);
    let crossNormal = cross(dx, dy);
    let areaSquared = dot(crossNormal, crossNormal);
    if (!(areaSquared >= 1e-12)) { return VisibilityGuide(vec3f(0.0), 0.0, 0.0, extent, depths, 0.0); }
    let normal = crossNormal * inverseSqrt(areaSquared);
    let pixelSize = abs(center.z) * 2.0 * max(camera.projection.x / camera.viewport.z,
                                              camera.projection.y / camera.viewport.w);
    let planeTolerance = max(0.16, pixelSize * 0.24);
    let depthTolerance = max(0.75, pixelSize * 5.0);
    // A nearby raised surface can meet this receiver. Use the same four
    // depths as the plane fit. Reject distant silhouettes and camera seams.
    let z = vec4f(left.z, right.z, above.z, below.z);
    let heights = abs(vec4f(dot(left - center, normal), dot(right - center, normal),
                            dot(above - center, normal), dot(below - center, normal)));
    let near = select(vec4f(0.0), heights, (z > vec4f(center.z)) & (z < vec4f(0.0))) *
               (1.0 - smoothstep(vec4f(depthTolerance), vec4f(2.0 * depthTolerance), z - center.z));
    let contact = smoothstep(2.0 * planeTolerance, 5.0 * planeTolerance,
                             max(max(near.x, near.y), max(near.z, near.w)));
    return VisibilityGuide(normal, planeTolerance, depthTolerance, extent, depths, contact);
}

// Preserve a traced contact under the soft filter and allow its immediate
// shadow to reach the edge. Without same-plane shadow evidence the change
// is exactly zero. This never adds an AO sample or darkens a flat lit floor.
fn contact_delta(delta: vec3f, contact: f32) -> vec3f {
    let edge = select(max(delta - 0.16, delta * 1.6), delta * 0.25, delta > vec3f(0.0));
    return mix(delta, edge, contact);
}

fn visibility_weight(at: vec2i, center: vec3f, guide: VisibilityGuide, i: i32) -> f32 {
    let nearby = receiver_at_depth(at + disk[i], guide.depthExtent, guide.depths[i]);
    if (!(nearby.z < 0.0)) { return 0.0; }
    let delta = nearby - center;
    let planeError = dot(delta, guide.normal) / guide.planeTolerance;
    let depthError = delta.z / guide.depthTolerance;
    let spatial = select(select(0.38, 0.65, i < 8), 0.82, i < 4);
    return spatial * exp2(-(planeError * planeError + depthError * depthError));
}

fn filter_visibility(at: vec2i, center: vec3f, centerVisibility: f32,
                     taps: array<f32, 12>, eligible: u32, worldShadow: bool) -> f32 {
    let guide = visibility_guide(at, center);
    if (guide.planeTolerance == 0.0) { return centerVisibility; }
    var sum = centerVisibility;
    var total = 1.0;
    for (var i = 0; i < 12; i++) {
        if ((eligible & (1u << u32(i))) == 0u) { continue; }
        let weight = visibility_weight(at, center, guide, i);
        sum += taps[i] * weight;
        total += weight;
    }
    let filtered = sum / total;
    if (!worldShadow) { return filtered; }
    return saturate(centerVisibility + contact_delta(vec3f(filtered - centerVisibility), guide.contact).x);
}
)wgsl";

constexpr char kAmbientComposite[] = R"wgsl(
fn filter_ambient(at: vec2i, centerVisibility: f32) -> f32 {
    let gathered = gather_ambient_disk(at);
    if (!disk_varies(gathered, centerVisibility)) { return centerVisibility; }
    let taps = disk_values(gathered);
    let center = receiver(at);
    if (center.z >= 0.0) { return 1.0; }
    return filter_visibility(at, center, centerVisibility, taps, 0xfffu, false);
}

@fragment fn fs_ambient(@builtin(position) pixel: vec4f,
                        @location(0) @interpolate(flat) samples: u32) -> CompositeOutput {
    let at = vec2i(pixel.xy);
    let cover = load_foreground(at);
    if (cover.a > 0.0) { return composite_output(at, samples, apply_ambient(cover, 1.0)); }
    if ((camera.flags & msaa4) != 0u && any(cover.rgb > vec3f(0.0)) &&
        (keep_raster_highlight(at, cover) || additive_edge(at, cover.rgb, true))) {
        return composite_output(at, samples, vec4f(0, 0, 0, 1));
    }
    return composite_output(at, samples, apply_ambient(cover, filter_ambient(at, textureLoad(visibility, at, 0).b)));
}
)wgsl";

constexpr char kLightingComposite[] = R"wgsl(
@group(0) @binding(4) var receiverMaterial: texture_2d<f32>;
@group(0) @binding(5) var receiverLighting: texture_2d<u32>;

fn can_replace_material(material: vec4f, cover: vec4f) -> bool {
    // A partial material resolve can mix several receivers under MSAA. Keep
    // their original color, using the native receiver match only on opaque
    // material pixels. Only a character receiver can own the AO-only marker;
    // a black overlay over world geometry can have that same foreground alpha.
    let protectedCharacter = round(material.a * 255.0) == 254.0;
    let characterMarker = protectedCharacter && round(cover.a * 255.0) == 64.0;
    return (material.a >= 0.999 || protectedCharacter) && all(cover.rgb == vec3f(0.0)) &&
           (cover.a == 0.0 || characterMarker);
}

// A soft facial detail is a source-over layer on the lit character. Its
// RGB is already premultiplied. The alpha attachment starts at zero or
// the AO marker, so 1 - storedAlpha = (1 - marker) * (1 - detailAlpha).
fn relit_transmission(material: vec4f, cover: vec4f) -> f32 {
    if ((camera.flags & character_layer) != 0u && round(material.a * 255.0) == 254.0) {
        // At a depth edge the single-sample AO mask can miss the head
        // even when the detail passes. Alpha below the marker proves
        // this layer blended over clear, including at 4x MSAA.
        let marked = (camera.flags & character_layer_over_marker) != 0u && round(cover.a * 255.0) >= 64.0;
        let marker = select(0.0, 64.0 / 255.0, marked);
        if (cover.a > marker) { return (1.0 - cover.a) / (1.0 - marker); }
    }
    return select(0.0, 1.0, relight_material(material, cover));
}

fn fogged_shadow_character(alpha: f32) -> bool {
    return round(alpha * 255.0) == 193.0;
}

fn shadow_only_transmittance(material: vec4f, lighting: vec4u, cover: vec4f) -> f32 {
    if (lighting.a != 2u) { return 0.0; }
    if (lighting.g == 1u) { return select(0.0, 1.0, all(cover == vec4f(0.0))); }
    if (material.a >= 0.999 || projected_fog_tint(material.a)) {
        return 1.0 - cover.a;
    }
    if (fogged_shadow_character(material.a)) {
        let characterCoverage = cover.a == 0.0 || round(cover.a * 255.0) == 64.0;
        return select(0.0, 1.0, characterCoverage && all(cover.rgb == vec3f(0.0)));
    }
    // The material tag also identifies a character when AO is disabled,
    // or the single-sample mask missed the MSAA depth by one step.
    return select(0.0, 1.0, can_replace_material(material, cover));
}

fn apply_shadow_only(foreground: vec3f, ambient: vec4f, receiverTransmission: f32,
                     tint: vec3f, blocked: f32) -> vec4f {
    let shadowWeight = blocked * ambient.a;
    // The destination already includes premultiplied foreground color. Restore
    // its share of the shadow blend and tint only the visible part of the receiver.
    return vec4f(ambient.rgb + (foreground + tint * receiverTransmission) * shadowWeight,
                 ambient.a * (1.0 - blocked));
}

fn authored_transmittance(material: vec4f, lighting: vec4u, cover: vec4f) -> f32 {
    if (lighting.a != 3u && lighting.a != 4u) { return 0.0; }
    let decal = lighting.a == 4u && lighting.g == 1u;
    if (!decal && !projected_receiver_covered(material.a)) { return 0.0; }
    // UI receivers seed the foreground attachment with byte 64. World
    // receivers start at zero. Source-over, alpha-only coverage records
    // the fraction of this receiver that is visible through its overlays.
    let base = select(0.0, 64.0 / 255.0, lighting.a == 3u);
    if (cover.a < base) { return 0.0; }
    return (1.0 - cover.a) / (1.0 - base);
}

fn shadow_visibility(at: vec2i, material: vec4f, lighting: vec4u) -> f32 {
    let centerVisibility = textureLoad(visibility, at, 0).r;
    // The helper stores the baked receiver's light mask or the projector receiver's opacity in R.
    if (lighting.r == 0u) { return centerVisibility; }
    if ((camera.flags & filter_soft_shadows) == 0u) {
        // Only opted-in world projectors carry a filter opacity in sharp mode.
        // Keep half the center sample and one eighth from each axial neighbor.
        // Missing taps retain the center. Never mix cameras, other receiver
        // types or the foreground color into this one-pixel footprint.
        if (lighting.a != 4u || lighting.g != 0u) { return centerVisibility; }
        var coverage = centerVisibility;
        for (var i = 0; i < 4; i++) {
            let nearby = at + disk[i];
            if (any(nearby < camera.rect.xy) || any(nearby >= camera.rect.zw)) { continue; }
            let tap = textureLoad(visibility, nearby, 0).r;
            if (tap == centerVisibility) { continue; }
            let otherLighting = textureLoad(receiverLighting, nearby, 0);
            if (any(otherLighting != lighting)) { continue; }
            let otherMaterial = textureLoad(receiverMaterial, nearby, 0);
            if (projected_fog_tint(otherMaterial.a) != projected_fog_tint(material.a) ||
                authored_transmittance(otherMaterial, otherLighting, load_foreground(nearby)) <= 0.0) { continue; }
            coverage += (tap - centerVisibility) * 0.125;
        }
        return coverage;
    }

    let gathered = gather_red_disk(visibility, at);
    if (!disk_varies(gathered, centerVisibility)) { return centerVisibility; }
    let taps = disk_values(gathered);

    let center = receiver(at);
    if (!(center.z < 0.0)) { return centerVisibility; }
    let fogTint = projected_fog_tint(material.a);
    let extent = vec2i(textureDimensions(visibility)) - 1;
    var eligible = 0u;
    var hasVariation = false;
    for (var i = 0; i < 12; i++) {
        let nearby = at + disk[i];
        if (any(nearby < vec2i(0)) || any(nearby > extent)) { continue; }
        let otherLighting = textureLoad(receiverLighting, nearby, 0);
        if (otherLighting.a != lighting.a || otherLighting.r != lighting.r) { continue; }
        let otherMaterial = textureLoad(receiverMaterial, nearby, 0);
        let otherCover = load_foreground(nearby);
        if (lighting.a == 2u) {
            if (shadow_only_transmittance(otherMaterial, otherLighting, otherCover) <= 0.0) { continue; }
        } else if (projected_fog_tint(otherMaterial.a) != fogTint ||
                   authored_transmittance(otherMaterial, otherLighting, otherCover) <= 0.0) {
            continue;
        }
        eligible |= 1u << u32(i);
        hasVariation = hasVariation || taps[i] != centerVisibility;
    }
    if (!hasVariation) { return centerVisibility; }
    return filter_visibility(at, center, centerVisibility, taps, eligible, lighting.a == 2u);
}

const world_shadow_opacity = 0.70;

fn shadow_blocked(at: vec2i, material: vec4f, lighting: vec4u) -> f32 {
    if (camera.shadowTint.a == 0.0) { return 0.0; }
    let opacity = select(world_shadow_opacity, 1.0, lighting.a == 3u);
    return camera.shadowTint.a * opacity * (1.0 - shadow_visibility(at, material, lighting));
}

const minimum_direct = 3.0 / 255.0;

fn unoccluded_direct(packed: vec4f) -> vec3f {
    // The helper reserves alpha 1 for the original visibility layout.
    return vec3f(packed.rg, packed.a * (255.0 / 254.0));
}

fn unoccluded_channels(direct: vec3f, unoccluded: vec3f) -> vec3<bool> {
    // Blue uses 254 intervals instead of 255. A one-byte difference may
    // be quantization alone. Keep the original direct value when fully lit.
    let rounding = vec3f(0.0, 0.0, 1.001 / 255.0);
    return direct >= unoccluded - rounding;
}

fn direct_visibility(direct: vec3f, unoccluded: vec3f) -> vec3f {
    let fraction = min(direct / max(unoccluded, vec3f(minimum_direct)), vec3f(1.0));
    return select(fraction, vec3f(1.0), unoccluded_channels(direct, unoccluded));
}

fn relight_material(material: vec4f, cover: vec4f) -> bool {
    // A sparkle adds RGB without obscuring the surface. Keep testing
    // opacity, including the character's AO marker, for every filter tap.
    if ((camera.flags & preserve_additive_light) != 0u) {
        return can_replace_material(material, vec4f(0, 0, 0, cover.a));
    }
    return can_replace_material(material, cover);
}

// Roles 5 (GX 2x), 6 (dielectric) and 7 (metal) use the same material
// coverage as role 1. Their packed light values are decoded separately.
fn receiver_role(bits: u32) -> u32 {
    let role = bits & 7u;
    return select(role, 1u, role >= 5u);
}

fn filtered_direct(at: vec2i, direct: vec3f, unoccluded: vec3f) -> vec3f {
    if ((camera.flags & filter_soft_shadows) == 0u) { return direct; }
    if (all(unoccluded < vec3f(minimum_direct))) { return direct; }
    let centerVisibility = direct_visibility(direct, unoccluded);

    let extent = vec2i(textureDimensions(visibility));
    var taps: array<vec3f, 12>;
    var eligible = 0u;
    var hasVariation = false;
    for (var i = 0; i < 12; i++) {
        let nearby = at + disk[i];
        if (any(nearby < vec2i(0)) || any(nearby >= extent)) { continue; }
        let otherPacked = textureLoad(visibility, nearby, 0);
        if (otherPacked.a >= 1.0) { continue; }
        let otherLighting = textureLoad(receiverLighting, nearby, 0);
        if ((otherLighting.a & 7u) >= 6u || receiver_role(otherLighting.a) != 1u) { continue; }
        let otherUnoccluded = unoccluded_direct(otherPacked);
        let tolerance = vec3f(4.0 / 255.0) + 0.30 * max(unoccluded, otherUnoccluded);
        if (any(abs(unoccluded - otherUnoccluded) > tolerance)) { continue; }
        let valid = min(unoccluded, otherUnoccluded) >= vec3f(minimum_direct);
        if (!any(valid)) { continue; }
        let otherDirect = vec3f(otherLighting.rgb & vec3u(255u)) / 255.0;
        let otherVisibility = direct_visibility(otherDirect, otherUnoccluded);
        taps[i] = select(vec3f(-1.0), otherVisibility, valid);
        eligible |= 1u << u32(i);
        hasVariation = hasVariation || any(select(vec3<bool>(false), otherVisibility != centerVisibility, valid));
    }
    if (!hasVariation) { return direct; }

    let center = receiver(at);
    if (!(center.z < 0.0)) { return direct; }
    let guide = visibility_guide(at, center);
    if (guide.planeTolerance == 0.0) { return direct; }
    var delta = vec3f(0.0);
    var total = vec3f(1.0);
    for (var i = 0; i < 12; i++) {
        if ((eligible & (1u << u32(i))) == 0u) { continue; }
        let nearby = at + disk[i];
        let otherMaterial = textureLoad(receiverMaterial, nearby, 0);
        let otherCover = load_foreground(nearby);
        if (!relight_material(otherMaterial, otherCover)) { continue; }
        let weight = visibility_weight(at, center, guide, i);
        let channelWeight = select(vec3f(0.0), vec3f(weight), taps[i] >= vec3f(0.0));
        delta += (taps[i] - centerVisibility) * channelWeight;
        total += channelWeight;
    }
    // Apply only the change to the center's packed direct light. Identical
    // visibility keeps the original quantized value and all ambient light.
    let correction = contact_delta(delta / total, guide.contact);
    return clamp(direct + unoccluded * correction, vec3f(0.0), max(direct, unoccluded));
}

fn world_direct(at: vec2i, direct: vec3f) -> vec3f {
    let packed = textureLoad(visibility, at, 0);
    if (packed.a >= 1.0) { return direct; }
    let unoccluded = unoccluded_direct(packed);
    let shaded = filtered_direct(at, direct, unoccluded);
    let missing = select(unoccluded - shaded, vec3f(0.0), unoccluded_channels(shaded, unoccluded));
    return shaded + (1.0 - world_shadow_opacity) * missing;
}

fn fog_at(color: vec3f, at: vec2i) -> vec3f {
    if (camera.fogType == 0u) { return color; }
    let depth = abs(textureLoad(preparedDepth, at, 0).r);
    let forwardDepth = select(depth, 1.0 - depth, camera.depthRange.x == 0.0);
    let fogWeight = gx_fog_weight(camera.fogType, camera.fogAbc, forwardDepth);
    return mix(color, camera.fogColor.rgb, clamp(fogWeight, 0.0, 1.0));
}

// DXR packs a valid bit and three sqrt-encoded 4-bit channels above
// the receiver role. Accumulate the decoded irradiance in linear space.
fn bounce_rgb(bits: u32) -> vec3f {
    let rgb = vec3f((vec3u(bits) >> vec3u(3u, 7u, 11u)) & vec3u(15u)) / 15.0;
    return rgb * rgb;
}

fn filtered_bounce(at: vec2i, bits: u32) -> vec3f {
    let value = bounce_rgb(bits);
    let center = receiver(at);
    if (!(center.z < 0.0)) { return value; }
    let guide = visibility_guide(at, center);
    if (guide.planeTolerance == 0.0) { return value; }
    var sum = value;
    var total = 1.0;
    for (var i = 0; i < 12; i++) {
        let nearby = at + disk[i];
        if (any(nearby < camera.rect.xy) || any(nearby >= camera.rect.zw)) { continue; }
        let tap = textureLoad(receiverLighting, nearby, 0).a;
        if ((tap & 0x8000u) == 0u || (tap & 7u) >= 6u || receiver_role(tap) != 1u) { continue; }
        let weight = visibility_weight(at, center, guide, i);
        if (weight < 0.01) { continue; }
        if (!relight_material(textureLoad(receiverMaterial, nearby, 0), load_foreground(nearby))) { continue; }
        sum += bounce_rgb(tap) * weight;
        total += weight;
    }
    return sum / total;
}

fn resolve_lit_highlights(linear: vec3f) -> vec3f {
    // Roll off bright receivers before fog and foreground. One multiplier
    // for all channels keeps the hue of sunlit paint and reflected light.
    let peak = max(linear.r, max(linear.g, linear.b));
    let knee = 0.64;
    if (peak <= knee) { return sqrt(linear); }
    let excess = peak - knee;
    let mapped = knee + (1.0 - knee) * excess / (1.0 - knee + excess);
    return sqrt(linear * (mapped / peak));
}

fn shaded_albedo(albedo: vec3f, light: vec3f, bits: u32, bounce: vec3f) -> vec3f {
    // The GX 2x combiner belongs only to the original display-space light.
    // Applying it to the independent irradiance quadruples the bounce.
    let base = albedo * light * select(1.0, 2.0, (bits & 7u) == 5u);
    if ((bits & 0x8000u) == 0u) { return min(base, vec3f(1.0)); }
    return resolve_lit_highlights(base * base + albedo * albedo * bounce);
}

// The existing two images carry two independent terms for a physical
// material. Keep the additive reflection separate from the full-resolution
// base texture until the final linear-light multiplication.
fn pbr_direct(packed: vec3u) -> vec3f {
    let d = vec3f(packed & vec3u(255u)) / 255.0;
    return d * d / max(vec3f(0.00001), 1.0 - d * d);
}

fn pbr_color(at: vec2i, albedo: vec3f, raw: vec3u, bits: u32, gain: f32) -> vec3f {
    let ambient = vec3f(raw >> vec3u(8u)) / 255.0;
    let direct = pbr_direct(raw);
    let spec = textureLoad(visibility, at, 0).rga;
    var illumination = bounce_rgb(bits);
    var reflection = spec * spec;
    var total = 1.0;
    let center = receiver(at);
    if (center.z < 0.0) {
        let guide = visibility_guide(at, center);
        if (guide.planeTolerance > 0.0) {
            for (var i = 0; i < 12; i++) {
                let nearby = at + disk[i];
                if (any(nearby < camera.rect.xy) || any(nearby >= camera.rect.zw)) { continue; }
                let tap = textureLoad(receiverLighting, nearby, 0);
                if ((tap.a & 0x8007u) != (bits & 0x8007u)) { continue; }
                let neighbor = textureLoad(receiverMaterial, nearby, 0);
                if (!relight_material(neighbor, load_foreground(nearby))) { continue; }
                let weight = visibility_weight(at, center, guide, i);
                if (weight < 0.01) { continue; }
                let otherSpec = textureLoad(visibility, nearby, 0).rga;
                // A sharp highlight can be much brighter than its footprint.
                // Guide the reconstruction so it does not spread over a rim.
                let ds = otherSpec - spec;
                let w = weight / (1.0 + 12.0 * dot(ds, ds));
                illumination += w * bounce_rgb(tap.a);
                reflection += w * otherSpec * otherSpec;
                total += w;
            }
        }
    }
    let linear = albedo * albedo * (direct + ambient * ambient * gain + illumination / total) + reflection / total;
    return resolve_lit_highlights(linear);
}

struct CompositeReceiver {
    cover: vec4f,
    material: vec4f,
    lighting: vec4u,
    lightingBits: u32,
    transmittance: f32,
};

fn load_composite_receiver(at: vec2i) -> CompositeReceiver {
    let cover = load_foreground(at);
    let material = textureLoad(receiverMaterial, at, 0);
    let raw = textureLoad(receiverLighting, at, 0);
    let lighting = vec4u(raw.rgb, receiver_role(raw.a));
    return CompositeReceiver(cover, material, lighting, raw.a, authored_transmittance(material, lighting, cover));
}

// In E. Gadd's Garage, a fully lit surface can share an MSAA edge
// with a blended board layer behind the host's glove. Keep those writes
// separate. Reject the other group before filtering any shadow or AO.
fn lighting_receiver(at: vec2i, samples: u32) -> CompositeReceiver {
    let sample = load_composite_receiver(at);
    let group = samples >> 4u;
    if (group != 0u) {
        let replace = sample.lighting.a == 1u && relit_transmission(sample.material, sample.cover) > 0.0;
        if ((group == 1u) != replace) { discard; }
    }
    return sample;
}

fn apply_lighting(at: vec2i, sample: CompositeReceiver, ambientVisibility: f32) -> vec4f {
    let cover = sample.cover;
    let material = sample.material;
    let lighting = sample.lighting;
    let transmittance = sample.transmittance;
    if (transmittance > 0.0) {
        let blocked = shadow_blocked(at, material, lighting);
        let ambient = select(mix(0.659, 1.0, ambientVisibility), 1.0, lighting.a == 3u);
        if (blocked == 0.0 && ambient == 1.0) { return vec4f(0, 0, 0, 1); }
        // With ambient occlusion alone, shade the already drawn surface.
        // Rebuilding it from the projection material here would lose the
        // painted floor shadows and blends visible in the original frame.
        if (blocked == 0.0 && lighting.g == 0u) {
            return apply_ambient(cover, ambientVisibility);
        }
        let decal = lighting.a == 4u && lighting.g == 1u;
        if (decal || projected_fog_tint(material.a)) {
            // The EFB already contains this receiver's own fog. Blend with
            // the fogged tint and preserve the premultiplied foreground
            // from the original draw order.
            var tint = material.rgb;
            if (decal) { tint = fog_at(camera.shadowTint.rgb, at); }
            let retained = (1.0 - blocked) * ambient;
            let added = cover.rgb * (1.0 - retained) + tint * (transmittance * blocked * ambient);
            return vec4f(added, retained);
        }
        // Reconstruct the visible foreground over the ray-shaded receiver.
        // Additive effects contribute color with no loss of transmittance.
        var base = fog_at(mix(material.rgb, camera.shadowTint.rgb, blocked), at) * ambient;
        if (lighting.a == 4u && lighting.g == 2u) {
            // A shoe's AO coverage marker can land on the pad at its
            // silhouette. It is not the opacity of the additive star.
            // Preserve the raster contact under covered foreground pixels.
            let restore = 1.0 - ambient;
            if (cover.a > 0.0) { return vec4f(cover.rgb * restore, ambient); }
            // A saturated channel has lost the part of the glow above
            // white. Recover only the headroom needed after AO, never
            // making the original raster contact brighter.
            let excess = max(material.rgb + cover.rgb - vec3f(1.0), vec3f(0.0));
            let raster = vec4f(min(cover.rgb * restore + excess * ambient, vec3f(restore)), ambient);
            // The glowing choice pads need extra contrast on a 20% contact.
            // Applying it to moving sparks or dust darkens their edges.
            if ((camera.flags & preserve_additive_light) == 0u && any(cover.rgb > vec3f(0.0))) {
                let contact = mix(material.rgb, camera.shadowTint.rgb, blocked / world_shadow_opacity);
                base = min(base, fog_at(contact, at));
            }
            // At the rim, crossfade from the original filtered map to
            // the ray result. Both terms contain a single shadow.
            let scale = max(camera.shadowTint.a * world_shadow_opacity, 1e-6);
            let traced = vec4f(cover.rgb + base * transmittance, 0.0);
            return mix(raster, traced, saturate(blocked / scale));
        }
        return vec4f(cover.rgb + base * transmittance, 0.0);
    }
    let shadowOnly = shadow_only_transmittance(material, lighting, cover);
    if (shadowOnly > 0.0) {
        let blocked = shadow_blocked(at, material, lighting);
        let ambient = apply_ambient(cover, ambientVisibility);
        if (blocked == 0.0) { return ambient; }
        let hasFogTint = lighting.g == 0u &&
            (projected_fog_tint(material.a) || fogged_shadow_character(material.a));
        let tint = select(fog_at(camera.shadowTint.rgb, at), material.rgb, hasFogTint);
        return apply_shadow_only(cover.rgb, ambient, shadowOnly, tint, blocked);
    }
    let through = relit_transmission(material, cover);
    if (lighting.a != 1u || through <= 0.0) {
        // A hit in Circuit Maximus lights up behind the player. At the
        // rim, sample zero can see the whole flash while other samples
        // show an unlit character. Keep that blend if there is no receiver.
        let flash = msaa4 | impact_flash;
        if ((camera.flags & flash) == flash && ambientVisibility < 1.0 &&
            lighting.a == 0u && material.a == 0.0 && cover.a == 0.0 &&
            all(cover.rgb > vec3f(0.0)) && glow_falloff(at, cover.rgb)) {
            return vec4f(0, 0, 0, 1);
        }
        // One sample sees the green pad or its overlap with the blue
        // spiral. Other samples can still show the player. Preserve the
        // blend at the boundary instead of restoring the full glow.
        let launchLight = (camera.flags & pad_glow) != 0u &&
            ((cover.r == 0.0 && cover.b == 0.0) ||
             (cover.r < 1.0 && cover.g == 1.0 && cover.b == 1.0));
        if ((camera.flags & msaa4) != 0u && ambientVisibility < 1.0 &&
            lighting.a == 1u && material.a >= 0.999 && cover.a == 0.0 &&
            any(cover.rgb > vec3f(0.0)) && additive_edge(at, cover.rgb, launchLight)) {
            return vec4f(0, 0, 0, 1);
        }
        return apply_ambient(cover, ambientVisibility);
    }
    let gain = mix(0.45, 1.0, select(ambientVisibility, 1.0, cover.a > 0.0));
    if ((sample.lightingBits & 7u) >= 6u) {
        let color = pbr_color(at, material.rgb, lighting.rgb, sample.lightingBits, gain);
        return vec4f(fog_at(color, at) * through + cover.rgb, 0.0);
    }
    let direct = world_direct(at, vec3f(lighting.rgb & vec3u(255u)) / 255.0);
    let ambient = vec3f(lighting.rgb >> vec3u(8u)) / 255.0;
    let light = min(direct + ambient * gain, vec3f(1.0));
    var bounce = vec3f(0.0);
    if ((sample.lightingBits & 0x8000u) != 0u) {
        bounce = filtered_bounce(at, sample.lightingBits);
    }
    let color = fog_at(shaded_albedo(material.rgb, light, sample.lightingBits, bounce), at);
    // Zero destination weight replaces the whole shaded receiver color.
    // The EFB's alpha, depth and motion attachments are left as drawn.
    return vec4f(color * through + cover.rgb, 0.0);
}

fn lighting_samples(samples: u32, sample: CompositeReceiver) -> u32 {
    // PBR always carries a bounce, freeing the validity bit for the
    // smooth convex owner. Never promote foreground or partial albedo.
    let smoothSurface = (sample.lightingBits & 0x8006u) == 0x8006u &&
                 relight_material(sample.material, sample.cover);
    return select(samples, samples | 128u, smoothSurface);
}

@fragment fn fs_lighting(@builtin(position) pixel: vec4f,
                         @location(0) @interpolate(flat) samples: u32) -> CompositeOutput {
    let at = vec2i(pixel.xy);
    let sample = lighting_receiver(at, samples);
    return composite_output(at, lighting_samples(samples, sample), apply_lighting(at, sample, 1.0));
}

@fragment fn fs_lighting_coverage(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    let at = vec2i(pixel.xy);
    let material = textureLoad(receiverMaterial, at, 0);
    let raw = textureLoad(receiverLighting, at, 0);
    let lighting = vec4u(raw.rgb, receiver_role(raw.a));
    let cover = load_foreground(at);
    if (authored_transmittance(material, lighting, cover) > 0.0) {
        if (projected_fog_tint(material.a)) { return vec4f(1, 0.5, 0, 0); }
        return select(vec4f(1, 1, 0, 0), vec4f(0, 1, 1, 0), lighting.a == 3u);
    }
    if (shadow_only_transmittance(material, lighting, cover) > 0.0) { return vec4f(0, 0, 1, 0); }
    let replaced = lighting.a == 1u && relit_transmission(material, cover) > 0.0;
    return select(vec4f(0, 0, 0, 1), vec4f(0, 1, 0, 0), replaced);
}
)wgsl";

constexpr char kLightingWithAmbient[] = R"wgsl(
@fragment fn fs_lighting_with_ambient(@builtin(position) pixel: vec4f,
                                      @location(0) @interpolate(flat) samples: u32) -> CompositeOutput {
    let at = vec2i(pixel.xy);
    let sample = lighting_receiver(at, samples);
    let tag = round(sample.material.a * 255.0);
    let character = tag == 254.0 || tag == 193.0;
    let needsAmbient = select(sample.cover.a == 0.0 && !character, sample.lighting.a != 3u,
                              sample.transmittance > 0.0);
    var ambientVisibility = 1.0;
    if (needsAmbient && !keep_raster_highlight(at, sample.cover)) {
        ambientVisibility = filter_ambient(at, textureLoad(visibility, at, 0).b);
    }
    return composite_output(at, lighting_samples(samples, sample), apply_lighting(at, sample, ambientVisibility));
}
)wgsl";

// Bind sceneDepth as texture_depth_2d or texture_depth_multisampled_2d.
constexpr char kPrepareDepth[] = R"wgsl(
struct Params {
    viewport: vec4f,
    sampleOffset: vec2f,
    clearDepth: f32,
    flags: u32,
};
@group(0) @binding(0) var<uniform> p: Params;
@group(0) @binding(2) var inherited: texture_2d<f32>;
@group(0) @binding(3) var decalBefore: texture_2d<f32>;
@group(0) @binding(4) var decalAfter: texture_2d<f32>;
@group(0) @binding(5) var foreground: texture_2d<f32>;
@group(0) @binding(6) var projectedReceiver: texture_2d<f32>;

@fragment fn fs_depth(@builtin(position) pixel: vec4f) -> @location(0) f32 {
    return receiver_depth(pixel, textureLoad(sceneDepth, vec2i(pixel.xy), 0));
}
fn receiver_depth(pixel: vec4f, depth: f32) -> f32 {
    let at = vec2i(pixel.xy);
    let samplePosition = pixel.xy + p.sampleOffset;
    if (any(samplePosition < p.viewport.xy) || any(samplePosition >= p.viewport.xy + p.viewport.zw)) {
        return p.clearDepth;
    }
    if ((p.flags & 1u) != 0u && depth == textureLoad(inherited, at, 0).r) {
        return p.clearDepth;
    }
    if ((p.flags & 4u) != 0u) {
        let alpha = textureLoad(foreground, at, 0).a;
        if (alpha > 0.5) {
            // A partially covered face still needs lighting behind the
            // detail. Keep fully opaque overlays and sky out of the rays.
            let projected = (p.flags & 8u) != 0u &&
                projected_receiver_covered(textureLoad(projectedReceiver, at, 0).a);
            let face = (p.flags & 64u) != 0u && alpha < 1.0 &&
                round(textureLoad(projectedReceiver, at, 0).a * 255.0) == 254.0;
            if (!projected && !face) { return p.clearDepth; }
        }
    }
    if ((p.flags & 2u) != 0u && depth == textureLoad(decalAfter, at, 0).r) {
        // Contact decals alter depth to avoid z fighting. Cast from the
        // original terrain while letting later meshes win the depth test.
        // Flag actual restorations so lighting can preserve the decal color.
        let before = textureLoad(decalBefore, at, 0).r;
        // A space over an open grate is a receiver in its own right.
        // Tag its visible depth in [2,3] for loadViewPosition. The
        // restored terrain depth below would put stripes on the space.
        if ((p.flags & 16u) != 0u && before != depth && depth != p.clearDepth) {
            return 2.0 + depth;
        }
        if (before != depth && before != p.clearDepth) {
            return bitcast<f32>(bitcast<u32>(before) | 0x80000000u);
        }
        return before;
    }
    return depth;
}
)wgsl";
} // namespace mp6::rt
