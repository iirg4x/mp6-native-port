#pragma once
#include <cassert>
#include <string>
#include "ambient_occlusion_denoise_shader.hpp"

/* Port GTAO: analytic horizon integration adapted from Jimenez et al. (2016)
 * and Intel XeGTAO. Scalar integration only, not the complete XeGTAO pipeline.
 * Intel's MIT notice is embedded below and shipped in res/licenses/XeGTAO.txt.
 * MP6 retains R32 depth, deterministic sampling and its dual-plane denoiser. */
// Depth preparation and the foliage seed only use the declarations and
// entries below. Keep the GTAO integration and filters out of their modules.
inline std::string ao_depth_shader(bool preparedDepth, bool attachmentDepth, bool multisampledDepth,
                                   bool decals = true, bool reducedDepth = false, bool xegtaoDepth = false,
                                   bool wholeView = false) {
assert(!reducedDepth || preparedDepth);
assert(!xegtaoDepth || (attachmentDepth && preparedDepth && !reducedDepth));
std::string shader = R"wgsl(
// Copyright (C) 2016-2021, Intel Corporation
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
struct Params {
    projection: vec4f, // tan(fov/2), aspect, near, far
    viewport: vec4f,
    scissor: vec4f,
    depth: vec4f, // GX min, max, reversed Z, maximum darkening
    sizes: vec4f, // full width/height, AO width/height
)wgsl";
if (reducedDepth) shader += "    aoBase: vec4f, // xy origin in the full AO grid\n";
shader += R"wgsl(};
@group(0) @binding(0) var<uniform> p: Params;
@group(0) @binding(1) var sceneDepth: texture_2d<f32>;
// Visibility + view normal. NEVER store linear depth in a half-float channel:
// its quantization produces contour bands on the board's sloping surfaces.
@group(0) @binding(2) var obscurance: texture_2d<f32>;
@group(0) @binding(3) var decalBefore: texture_2d<f32>;
@group(0) @binding(4) var decalAfter: texture_2d<f32>;
@group(0) @binding(5) var foliageColor: texture_2d<f32>;
// Depth preparation only: the depth when this camera started, or 1x1 -1.
@group(0) @binding(7) var inheritedDepth: texture_2d<f32>;

@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let xy = array<vec2f, 3>(vec2f(-1, 1), vec2f(-1, -3), vec2f(3, 1));
    return vec4f(xy[i], 0, 1);
}

// The game's depth/alpha tests produced this exact full-resolution coverage,
// including filtered low-alpha texels. Only remove a decal while its depth is
// STILL the visible depth: later characters/effects must never be erased.
// This is a private AO input, never written back to the game's depth buffer.
fn decal_depth(pixel: vec4f) -> f32 {
)wgsl";
shader += reducedDepth ? R"wgsl(
    let at = min(vec2i((floor(pixel.xy + p.aoBase.xy) + 0.5) * p.sizes.xy / p.sizes.zw), vec2i(p.sizes.xy) - 1);
)wgsl" : R"wgsl(
    let at = vec2i(pixel.xy);
)wgsl";
if (preparedDepth) shader += R"wgsl(
    // Water is neither an AO receiver nor an occluder. Remove its visible
    // coverage from the private depth input as well as the final composite;
    // masking only the composite leaves water edges shading adjacent land.
    // The no-foreground binding is a 1x1 transparent texture.
    let maskAt = clamp(at, vec2i(0), vec2i(textureDimensions(foliageColor)) - 1);
    // Alpha 1 (water, sky) leaves AO depth; characters mark 0.25: no AO on
    // them, but their depth still shades the ground.
    if (textureLoad(foliageColor, maskAt, 0).a > 0.5) { return 0.0; }
)wgsl";
shader += R"wgsl(
    let current = textureLoad(sceneDepth, at, 0).r;
    let before = textureLoad(decalBefore, at, 0).r;
    let after = textureLoad(decalAfter, at, 0).r;
)wgsl";
shader += preparedDepth ? R"wgsl(
    // Depth this camera did not draw is an earlier camera's, projected through
    // that camera: neither a receiver nor an occluder here.
    let inheritedAt = min(at, vec2i(textureDimensions(inheritedDepth)) - 1);
    if (current == textureLoad(inheritedDepth, inheritedAt, 0).r) { return 0.0; }
    return prepare_depth(select(current, before, current == after && before != after));
)wgsl" : R"wgsl(
    return select(current, before, current == after && before != after);
)wgsl";
shader += R"wgsl(
}

@fragment fn fs_decal_depth(@builtin(position) pixel: vec4f) -> @location(0) f32 {
    return decal_depth(pixel);
}

struct FoliageSeed {
    @location(0) color: vec4f,
    @builtin(frag_depth) depth: f32,
};
@fragment fn fs_foliage_seed(@builtin(position) pixel: vec4f) -> FoliageSeed {
    return FoliageSeed(vec4f(0), textureLoad(sceneDepth,vec2i(pixel.xy),0).r);
}

fn foliage_visibility(pixel: vec2f, visibility: f32) -> vec4f {
    let at=clamp(vec2i(pixel),vec2i(0),vec2i(textureDimensions(foliageColor))-1);
    // Water's visible-fragment mask shares the existing full-resolution
    // coverage target. Do not blur it or apply terrain AO through its color.
    if (textureLoad(foliageColor,at,0).a > 0.0) { return vec4f(0,0,0,1); }
    let foreground=textureLoad(foliageColor,at,0).rgb;
    // Scene = background * transmission + premultiplied foreground.
    // ONE / SRC_ALPHA blending yields Scene*V + foreground*(1-V), preserving
    // the foreground exactly while shading only the background contribution.
    // Mixing V with transmission instead still darkens colored alpha edges.
    return vec4f(foreground*(1.0-visibility),visibility);
}

fn inside(uv: vec2f) -> bool {
)wgsl";
shader += wholeView ? R"wgsl(
    let lo = vec2f(0);
    let hi = vec2f(1);
)wgsl" : R"wgsl(
    let lo = max(p.viewport.xy, p.scissor.xy);
    let hi = min(p.viewport.xy + p.viewport.zw, p.scissor.xy + p.scissor.zw);
)wgsl";
shader += R"wgsl(
    return all(uv >= lo) && all(uv < hi) && all(uv >= vec2f(0)) && all(uv < vec2f(1));
}

fn depth_uv(uv: vec2f) -> vec2f {
)wgsl";
shader += reducedDepth ? R"wgsl(
    return (floor(uv * p.sizes.zw) + 0.5) / p.sizes.zw;
)wgsl" : R"wgsl(
    return (floor(uv * p.sizes.xy) + 0.5) / p.sizes.xy;
)wgsl";
shader += R"wgsl(
}

)wgsl";
// Board decal cleanup already writes an R32 target. Convert there once, not
// at every horizon/normal/denoise/reconstruction tap. No extra pass, texture,
// precision reduction or change to the compatibility depth-copy schedule.
if (preparedDepth) shader += R"wgsl(
fn prepare_depth(raw: f32) -> f32 {
    let forward = select(raw, 1.0 - raw, p.depth.z > 0.5);
    let d = (forward - p.depth.x) / (p.depth.y - p.depth.x);
    if (d < 0.0 || d >= 0.999999) { return 0.0; }
    let n = p.projection.z;
    let f = p.projection.w;
    return n * f / (f - d * (f - n));
}
)wgsl";
// The ordered preparation pass can sample the original attachment directly.
// Sample zero exactly matches Aurora's existing single/MSAA depth snapshot.
// Only this pipeline uses the depth-typed binding; GTAO and reconstruction
// continue reading the same full-precision prepared R32 texture.
if (attachmentDepth) {
    const auto replace = [&](const std::string &from, const std::string &to) {
        size_t at = 0;
        while ((at = shader.find(from, at)) != std::string::npos) {
            shader.replace(at, from.size(), to);
            at += to.size();
        }
    };
    replace("var sceneDepth: texture_2d<f32>;", multisampledDepth ?
            "var sceneDepth: texture_depth_multisampled_2d;" : "var sceneDepth: texture_depth_2d;");
    replace("textureLoad(sceneDepth, at, 0).r", "textureLoad(sceneDepth, at, 0)");
    replace("textureLoad(sceneDepth,vec2i(pixel.xy),0).r", "textureLoad(sceneDepth,vec2i(pixel.xy),0)");
    if (!decals) {
        replace("    let before = textureLoad(decalBefore, at, 0).r;\n", "");
        replace("    let after = textureLoad(decalAfter, at, 0).r;\n", "");
        replace("select(current, before, current == after && before != after)", "current");
    }
    if (xegtaoDepth) {
    replace("    sizes: vec4f, // full width/height, AO width/height\n",
            "    sizes: vec4f, // full width/height, AO width/height\n"
            "    upstream: vec4f, // xy image origin, zw XeGTAO depth unpack mul/add\n");
    shader += R"wgsl(
struct UpstreamDepth {
    @location(0) receiver: f32,
    @location(1) canonical: f32,
};
@fragment fn fs_prepare_xegtao(@builtin(position) pixel: vec4f) -> UpstreamDepth {
    // Match fs_canonical_depth's full-target pixel, including the clamp
    // past a padded right/bottom edge. All coverage tests stay full-size.
    let at = min(vec2i(pixel.xy) + vec2i(p.upstream.xy), vec2i(p.sizes.xy) - 1);
    let center = vec2f(at) + 0.5;
    if (!inside(center / p.sizes.xy)) { return UpstreamDepth(0.0, 1.0); }
    let z = decal_depth(vec4f(center, pixel.zw));
    if (!(z > 0.0)) { return UpstreamDepth(0.0, 1.0); }
    return UpstreamDepth(1.0, clamp(p.upstream.w - p.upstream.z / z, 0.0, 1.0));
}
)wgsl";
    }
}
return shader;
}

inline std::string ambient_occlusion_shader(bool compatibility, bool preparedDepth = false,
                                          bool attachmentDepth = false, bool multisampledDepth = false,
                                          bool decals = true,
                                          bool reducedDepth = false, bool debugView = false,
                                          bool xegtaoDepth = false, bool wholeView = false,
                                          bool grouped = false) {
assert(!grouped || wholeView);
assert(!wholeView || (preparedDepth && reducedDepth && !attachmentDepth));
std::string shader = ao_depth_shader(preparedDepth, attachmentDepth, multisampledDepth, decals, reducedDepth,
                                     xegtaoDepth, wholeView);
if (attachmentDepth) return shader;
// Keep screen-space positions, the noise pattern and every filter tap
// in global coordinates. Only the signal and prepared R32 loads are local.
shader += reducedDepth && !wholeView ? R"wgsl(
fn ao_origin() -> vec2i { return vec2i(p.aoBase.xy); }
)wgsl" : R"wgsl(
fn ao_origin() -> vec2i { return vec2i(0); }
)wgsl";
shader += grouped ? R"wgsl(
@group(0) @binding(8) var unfiltered: texture_2d<f32>;
fn signal_at(at: vec2i) -> vec4f {
    let coord = at - ao_origin();
    let stripe = textureLoad(obscurance, vec2i(coord.x, coord.y >> 2u), 0);
    return vec4f(stripe[coord.y & 3], textureLoad(unfiltered, coord, 0).gba);
}
)wgsl" : R"wgsl(
fn signal_at(at: vec2i) -> vec4f {
    return textureLoad(obscurance, at - ao_origin(), 0);
}
)wgsl";
shader += R"wgsl(

fn linear_depth(uv: vec2f) -> f32 {
    let at = clamp(vec2i(uv * p.sizes.xy), vec2i(0), vec2i(p.sizes.xy) - 1);
    let raw = textureLoad(sceneDepth, at - ao_origin(), 0).r;
)wgsl";
shader += preparedDepth ? R"wgsl(
    if (!inside(uv)) { return 0.0; }
    return raw;
)wgsl" : R"wgsl(
    let forward = select(raw, 1.0 - raw, p.depth.z > 0.5);
    let d = (forward - p.depth.x) / (p.depth.y - p.depth.x);
    if (!inside(uv) || d < 0.0 || d >= 0.999999) { return 0.0; }
    let n = p.projection.z;
    let f = p.projection.w;
    return n * f / (f - d * (f - n));
)wgsl";
shader += R"wgsl(
}

fn position(uv: vec2f, z: f32) -> vec3f {
    let ndc = (uv - p.viewport.xy) / p.viewport.zw * 2.0 - 1.0;
    return vec3f(ndc * vec2f(p.projection.y, -1.0) * p.projection.x * z, -z);
}

fn derivative(uv: vec2f, z: f32, step: vec2f, axis: u32) -> vec3f {
)wgsl";
if (reducedDepth) {
shader += wholeView ? R"wgsl(
    let lo = vec2f(0);
    let hi = vec2f(1);
)wgsl" : R"wgsl(
    let lo = max(vec2f(0), max(p.viewport.xy, p.scissor.xy));
    let hi = min(vec2f(1), min(p.viewport.xy + p.viewport.zw, p.scissor.xy + p.scissor.zw));
)wgsl";
shader += R"wgsl(
    // The center passed linear_depth. Only one coordinate changes, so
    // testing the two outer taps proves coverage for all four samples.
    let a = uv - step;
    let b = uv + step;
    let aa = uv - 2.0 * step;
    let bb = uv + 2.0 * step;
    var za = 0.0;
    var zb = 0.0;
    var zaa = 0.0;
    var zbb = 0.0;
    if ((aa[axis] >= lo[axis]) & (bb[axis] < hi[axis])) {
        za = horizon_depth(a * p.sizes.zw);
        zb = horizon_depth(b * p.sizes.zw);
        zaa = horizon_depth(aa * p.sizes.zw);
        zbb = horizon_depth(bb * p.sizes.zw);
    } else {
        za = linear_depth(a);
        zb = linear_depth(b);
        zaa = linear_depth(aa);
        zbb = linear_depth(bb);
    }
)wgsl";
} else shader += R"wgsl(
    let za = linear_depth(uv - step);
    let zb = linear_depth(uv + step);
    let zaa = linear_depth(uv - 2.0 * step);
    let zbb = linear_depth(uv + 2.0 * step);
)wgsl";
shader += R"wgsl(
    // Reciprocal depth is linear on a projected plane. Compare extrapolation
    // error, not camera proximity (which selects silhouettes on slopes).
    // Difference the two adjacent slopes in parallel. The scalar and
    // reduced-depth shaders must choose the same side of a narrow edge.
    let centerInv = 1.0 / z;
    let near = 1.0 / max(vec2f(za, zb), vec2f(1e-6));
    let far = 1.0 / max(vec2f(zaa, zbb), vec2f(1e-6));
    let error = abs((near - centerInv) + (near - far));
    let ea = select(1e20, error.x, za > 0.0 && zaa > 0.0);
    let eb = select(1e20, error.y, zb > 0.0 && zbb > 0.0);
    // A missing tap has no position. Projecting it at z=0 instead makes
    // the tangent point at the eye and its facing can flip at a silhouette.
    let plus = eb < ea;
    let neighbor = select(za, zb, plus);
    if (neighbor == 0.0) { return vec3f(0); }
    // Difference the depths first. Subtracting two large projected positions
    // loses the small slope of a distant surface. The signed depth term
    // changes sides, while the image-plane step is positive in both cases.
    let dz = select(z - neighbor, neighbor - z, plus);
    let ndc = (uv - p.viewport.xy) / p.viewport.zw * 2.0 - 1.0;
    let change = ndc * dz + (step * 2.0 / p.viewport.zw) * neighbor;
    return vec3f(change * vec2f(p.projection.y, -1.0) * p.projection.x, -dz);
}

fn surface_normal(uv: vec2f, z: f32, footprint: vec2f) -> vec3f {
    let center = position(uv, z);
    let vx = derivative(uv, z, vec2f(footprint.x / p.sizes.x, 0), 0u);
    let vy = derivative(uv, z, vec2f(0, footprint.y / p.sizes.y), 1u);
    var normal = cross(vx, vy);
    let normalLength = length(normal);
    if (normalLength < 0.000001) { return vec3f(0); }
    normal = normal / normalLength;
    return select(normal, -normal, dot(normal, -center) < 0.0);
}

fn horizon_arc(h: f32, n: f32) -> f32 {
    return (cos(n) + 2.0 * h * sin(n) - cos(2.0 * h - n)) * 0.25;
}
)wgsl";
if (!compatibility) shader += R"wgsl(

fn open_horizon_arc(n: f32, low: vec2f) -> f32 {
    // For a viewer-facing projected normal, the open endpoints are n +/- pi/2.
    // Integrate them directly; retain the general formula for FP excursions
    // outside that hemisphere at grazing angles.
    if (abs(n) > 1.570796326795) {
        let h = vec2f(-acos(clamp(low.y, -1.0, 1.0)), acos(clamp(low.x, -1.0, 1.0)));
        return horizon_arc(h.x, n) + horizon_arc(h.y, n);
    }
    return cos(n) + n * sin(n);
}
)wgsl";
shader += R"wgsl(
const gtaoRadius = 64.0; // world units, independent of resolution/camera zoom
)wgsl";
if (reducedDepth) {
shader += wholeView ? R"wgsl(
// Every snapped texel in the target is also in this viewport and scissor.
fn valid_horizon(uv: vec2f, at: vec2f) -> bool {
    return all((at >= vec2f(0)) & (at < p.sizes.zw));
}
)wgsl" : R"wgsl(
// Linear R32 preparation has already removed non-receivers. The 24
// horizon probes address the reduced grid only. Intersect the viewport,
// scissor and target once, keeping the original half-open rectangle.
fn valid_horizon(uv: vec2f, at: vec2f) -> bool {
    let lo = max(vec2f(0), max(p.viewport.xy, p.scissor.xy));
    let hi = min(vec2f(1), min(p.viewport.xy + p.viewport.zw, p.scissor.xy + p.scissor.zw));
    return all((uv >= lo) & (uv < hi));
}

)wgsl";
shader += R"wgsl(
// Call only for taps proven to be inside the viewport and texture.
fn horizon_depth(texel: vec2f) -> f32 {
    let at = vec2i(texel) - ao_origin();
    return textureLoad(sceneDepth, at, 0).r;
}

fn extend_horizon(delta: vec3f, elevation: f32, sz: f32, view: vec3f, low: f32, horizon: f32) -> f32 {
    // Zero contact or zero falloff cannot raise the horizon.
    if ((elevation <= 2.0) | (sz <= 0.0)) { return horizon; }
    let distance = length(delta);
    if (distance >= gtaoRadius) { return horizon; }
    let contact = smoothstep(2.0, 6.0, elevation);
    let falloff = clamp((gtaoRadius - distance) / (gtaoRadius * 0.7), 0.0, 1.0);
    let candidate = dot(delta, view) / max(distance, 1e-6);
    return max(horizon, mix(low, candidate, falloff * contact));
}
)wgsl";
}
shader += R"wgsl(

@fragment fn fs_ao(@builtin(position) local: vec4f) -> @location(0) vec4f {
    let pixel = vec4f(local.xy + vec2f(ao_origin()), local.zw);
    // Position and sampled depth MUST refer to the very same pixel center.
    // Subpixel UVs combined with nearest depth invent bumps even on a plane.
    let uv = depth_uv(pixel.xy / p.sizes.zw);
    let z = linear_depth(uv);
    if (z == 0.0) { return vec4f(1, 0, 0, 0); }
    let center = position(uv, z);
    let normal = surface_normal(uv, z, max(vec2f(1), ceil(p.sizes.xy / p.sizes.zw)));
    if (dot(normal, normal) < 0.5) { return vec4f(1, 0, 0, 0); }
    let radius = gtaoRadius;
    let projectedRadius = min(vec2f(0.08), radius / (2.0 * z * p.projection.x) *
                               p.viewport.zw / vec2f(p.projection.y, 1.0));
    let view = normalize(-center);
    let pi = 3.14159265359;
    // A fixed 4x4 interleave rotates the slices and offsets the steps per
    // pixel; the 7-tap bilateral blur averages it out. Without it, the wide
    // radius shows as concentric bands around every contact.
    let cell = vec2u(pixel.xy) & vec2u(3u);
    let sliceJitter = (f32((cell.x & 1u) * 2u + (cell.y & 1u)) + 0.5) / 4.0;
    let stepJitter = (f32((cell.x >> 1u) * 2u + (cell.y >> 1u)) + 0.5) / 4.0;
    var occluded = 0.0;
    var unoccluded = 0.0;
    // Three hemisphere slices, four distances on either side (24 depth taps).
    // Static noise only: the port has no TAA history to remove animated noise. Quadratic
    // spacing concentrates work at character contacts and small crevices.
    for (var slice = 0u; slice < 3u; slice++) {
        let angle = (f32(slice) + sliceJitter) * pi / 3.0;
        let direction = vec3f(cos(angle), sin(angle), 0);
        let axis = normalize(cross(direction, view));
        let tangent = normalize(cross(view, axis));
        let projected = normal - axis * dot(normal, axis);
        let projectedLength = length(projected);
        let n = atan2(dot(projected, tangent), dot(projected, view));
        let low = cos(vec2f(n + pi * 0.5, n - pi * 0.5));
        var horizon = low;
        let screenDirection = vec2f(direction.x, -direction.y) * projectedRadius;
        let minStep = 1.3 / max(length(screenDirection * p.sizes.xy), 1.3);
)wgsl";
if (reducedDepth) shader += R"wgsl(
        // The two horizons are independent. Reuse all four offsets
        // and visit distances in the same order on each side.
        let t0 = (0.0 + stepJitter) / 4.0;
        let offset0 = screenDirection * (t0 * t0 + minStep);
        let t1 = (1.0 + stepJitter) / 4.0;
        let offset1 = screenDirection * (t1 * t1 + minStep);
        let t2 = (2.0 + stepJitter) / 4.0;
        let offset2 = screenDirection * (t2 * t2 + minStep);
        let t3 = (3.0 + stepJitter) / 4.0;
        let offset3 = screenDirection * (t3 * t3 + minStep);
        for (var side = 0u; side < 2u; side++) {
            let sign = select(1.0, -1.0, side == 1u);
            let bottom = low[side];
            var high = bottom;
            // Project the four sample positions once. The center is
            // inside the clip and snapping is monotone along each ray.
            // When the farthest tap fits, all four integer loads are
            // in bounds. Otherwise only fetch the valid prefix.
            let at0 = floor((uv + offset0 * sign) * p.sizes.zw);
            let at1 = floor((uv + offset1 * sign) * p.sizes.zw);
            let at2 = floor((uv + offset2 * sign) * p.sizes.zw);
            let at3 = floor((uv + offset3 * sign) * p.sizes.zw);
            let uv0 = (at0 + 0.5) / p.sizes.zw;
            let uv1 = (at1 + 0.5) / p.sizes.zw;
            let uv2 = (at2 + 0.5) / p.sizes.zw;
            let uv3 = (at3 + 0.5) / p.sizes.zw;
            var z0 = 0.0;
            var z1 = 0.0;
            var z2 = 0.0;
            var z3 = 0.0;
            if (valid_horizon(uv3, at3)) {
                z0 = horizon_depth(at0);
                z1 = horizon_depth(at1);
                z2 = horizon_depth(at2);
                z3 = horizon_depth(at3);
            } else {
                if (valid_horizon(uv0, at0)) { z0 = horizon_depth(at0); }
                if (valid_horizon(uv1, at1)) { z1 = horizon_depth(at1); }
                if (valid_horizon(uv2, at2)) { z2 = horizon_depth(at2); }
            }
            let v0 = position(uv0, z0) - center;
            let v1 = position(uv1, z1) - center;
            let v2 = position(uv2, z2) - center;
            let v3 = position(uv3, z3) - center;
            let e0 = dot(normal, v0);
            let e1 = dot(normal, v1);
            let e2 = dot(normal, v2);
            let e3 = dot(normal, v3);
            if (all(vec4f(e0, e1, e2, e3) <= vec4f(2))) { continue; }
            high = extend_horizon(v0, e0, z0, view, bottom, high);
            high = extend_horizon(v1, e1, z1, view, bottom, high);
            high = extend_horizon(v2, e2, z2, view, bottom, high);
            high = extend_horizon(v3, e3, z3, view, bottom, high);
            horizon[side] = high;
        }
)wgsl";
else {
shader += R"wgsl(
        for (var step = 0u; step < 4u; step++) {
            let t = (f32(step) + stepJitter) / 4.0;
            let offset = screenDirection * (t * t + minStep);
            for (var side = 0u; side < 2u; side++) {
                let suv = depth_uv(uv + offset * select(1.0, -1.0, side == 1u));
                let sz = linear_depth(suv);
                if (sz > 0.0) {
                    let delta = position(suv, sz) - center;
)wgsl";
shader += compatibility ? R"wgsl(
                    let distance = length(delta);
                    // Short-range artistic bias suppresses authored joins;
                    // actual board decals are removed from AO depth separately.
                    let contact = smoothstep(2.0, 6.0, dot(normal, delta));
)wgsl" : R"wgsl(
                    // These samples have exactly zero weight in the original
                    // kernel. Reject them before square roots and integration.
                    let elevation = dot(normal, delta);
                    if (elevation <= 2.0) { continue; }
                    let distance = length(delta);
                    if (distance >= radius) { continue; }
                    let contact = smoothstep(2.0, 6.0, elevation);
)wgsl";
shader += R"wgsl(
                    let falloff = clamp((radius - distance) / (radius * 0.7), 0.0, 1.0);
                    let candidate = dot(delta, view) / max(distance, 1e-6);
                    horizon[side] = max(horizon[side], mix(low[side], candidate, falloff * contact));
                }
            }
        }
)wgsl";
}
shader += compatibility ? R"wgsl(
        let openAngles = vec2f(-acos(clamp(low.y, -1.0, 1.0)), acos(clamp(low.x, -1.0, 1.0)));
        let openArc = horizon_arc(openAngles.x, n) + horizon_arc(openAngles.y, n);
)wgsl" : R"wgsl(
        let openArc = open_horizon_arc(n, low);
)wgsl";
shader += R"wgsl(
        if (all(horizon == low)) {
            unoccluded += projectedLength * openArc;
            continue;
        }
        let angles = vec2f(-acos(clamp(horizon.y, -1.0, 1.0)), acos(clamp(horizon.x, -1.0, 1.0)));
        let visibleArc = horizon_arc(angles.x, n) + horizon_arc(angles.y, n);
        // Normalize against the same unoccluded slice quadrature. This avoids
        // darkening an entirely flat sloping map from a finite slice count.
        occluded += projectedLength * max(0.0, openArc - visibleArc);
        unoccluded += projectedLength * openArc;
    }
    let amount = clamp(2.5 * occluded / max(unoccluded, 1e-6), 0.0, 1.0);
    return vec4f(1.0 - p.depth.w * amount, normal);
}

fn ao_uv(at: vec2i) -> vec2f {
    // Retain the texel snap even on the reduced grid. Removing it changes
    // rounding at a few surface-weight boundaries on the Vulkan backend.
    return depth_uv((vec2f(at) + 0.5) / p.sizes.zw);
}

fn plane_weight(z: f32, delta: vec3f, normal: vec3f) -> f32 {
    // Tangent-plane distance lets the filter follow sloping ground.
    let tolerance = max(0.75, z * 0.0005);
    let edge = max(0.0, 1.0 - abs(dot(normal, delta)) / tolerance);
    return edge * edge;
}

fn surface_weight(center: vec3f, other: vec3f, normal: vec3f) -> f32 {
    return plane_weight(-center.z, other - center, normal);
}

struct FilterCenter {
    signal: vec4f,
    ray: vec3f,
    at: vec2i,
    z: f32,
}

)wgsl";
shader += reducedDepth ? R"wgsl(
fn filter_grid() -> vec2f { return p.sizes.zw; }
fn filter_texel(at: vec2i, uv: vec2f) -> vec2i { return at; }
)wgsl" : R"wgsl(
fn filter_grid() -> vec2f { return p.sizes.xy; }
// When the AO image is smaller than the depth buffer, use the
// same snapped depth texel as linear_depth.
fn filter_texel(at: vec2i, uv: vec2f) -> vec2i { return vec2i(uv * p.sizes.xy); }
)wgsl";
shader += R"wgsl(
fn filter_center(at: vec2i, uv: vec2f, z: f32, signal: vec4f) -> FilterCenter {
    return FilterCenter(signal, position(uv, 1.0), filter_texel(at, uv), z);
}

fn filter_tap(pair: vec2f, center: FilterCenter, sample: vec4f, at: vec2i, z: f32,
              spatial: f32) -> vec2f {
    // Compute the offset directly from two depth texels. Subtracting
    // the reconstructed view positions loses precision far from the eye.
    let step = 2.0 * vec2f(p.projection.y, -1.0) * p.projection.x / (p.viewport.zw * filter_grid());
    let delta = vec3f(vec2f(at - center.at) * step * z, 0.0) + center.ray * (z - center.z);
    let valid = (z > 0.0) & (dot(sample.gba, center.signal.gba) > 0.9);
    let w = spatial * plane_weight(center.z, delta, center.signal.gba) *
            plane_weight(z, delta, sample.gba) * select(0.0, 1.0, valid);
    // A constant signal must stay constant even when the target rounds
    // half floats down. Only accumulate changes from this receiver.
    return vec2f(pair.x + (sample.r - center.signal.r) * w, pair.y + w);
}

fn filter_value(sum: vec2f, center: FilterCenter) -> f32 {
    let invalid = (center.z == 0.0) | (dot(center.signal.gba, center.signal.gba) < 0.5);
    return select(center.signal.r + sum.x / max(sum.y, 1e-6), center.signal.r, invalid);
}

)wgsl";
if (grouped) {
    shader += R"wgsl(
// Each output pixel holds four consecutive visibility values. Keep
// the original normal (including its invalid sentinel) in the raw AO map.
fn stripe_signal(pixel: vec2i, vertical: bool) -> vec4f {
    let q = pixel - ao_origin();
    if (!vertical) { return textureLoad(obscurance, q, 0); }
    // The horizontal pass compacted only the visibility channel.
    let raw = textureLoad(unfiltered, q, 0);
    let filtered = textureLoad(obscurance, vec2i(q.x >> 2u, q.y), 0);
    return vec4f(filtered[q.x & 3], raw.gba);
}

fn stripe_center(at: vec2i, signal: vec4f) -> FilterCenter {
    return filter_center(at, ao_uv(at), textureLoad(sceneDepth, at, 0).r, signal);
}

fn group_filter(pixel: vec2f, axis: vec2i) -> vec4f {
    let vertical = axis.y != 0;
    let at = vec2i(pixel) * (vec2i(1) + axis * 3) + ao_origin();
    let limit = vec2i(p.sizes.zw) - 1;
    // Four neighboring seven-tap kernels cover ten distinct locations.
    let q0 = clamp(at - axis * 3, vec2i(0), limit);
    let v0 = stripe_signal(q0, vertical);
    let q1 = clamp(at - axis * 2, vec2i(0), limit);
    let v1 = stripe_signal(q1, vertical);
    let q2 = clamp(at - axis, vec2i(0), limit);
    let v2 = stripe_signal(q2, vertical);
    let q3 = clamp(at, vec2i(0), limit);
    let v3 = stripe_signal(q3, vertical);
    let q4 = clamp(at + axis, vec2i(0), limit);
    let v4 = stripe_signal(q4, vertical);
    let q5 = clamp(at + axis * 2, vec2i(0), limit);
    let v5 = stripe_signal(q5, vertical);
    let q6 = clamp(at + axis * 3, vec2i(0), limit);
    let v6 = stripe_signal(q6, vertical);
    let q7 = clamp(at + axis * 4, vec2i(0), limit);
    let v7 = stripe_signal(q7, vertical);
    let q8 = clamp(at + axis * 5, vec2i(0), limit);
    let v8 = stripe_signal(q8, vertical);
    let q9 = clamp(at + axis * 6, vec2i(0), limit);
    let v9 = stripe_signal(q9, vertical);
    if ((v3.r == 1.0) & (v4.r == 1.0) & (v5.r == 1.0) & (v6.r == 1.0) &
        (v7.r == 1.0) & (v8.r == 1.0) & (v9.r == 1.0) &
        (v0.r == 1.0) & (v1.r == 1.0) & (v2.r == 1.0)) {
        return vec4f(1);
    }
)wgsl";
    shader += compatibility ? R"wgsl(
    let c0 = stripe_center(q3, v3);
    var sum0 = vec2f(0);
    let c1 = stripe_center(q4, v4);
    var sum1 = vec2f(0);
    let c2 = stripe_center(q5, v5);
    var sum2 = vec2f(0);
    let c3 = stripe_center(q6, v6);
    var sum3 = vec2f(0);

    // Advance the shared window one texel per iteration. Each sum
    // visits offsets -3 through +3 in the original order and precision.
    var t0 = v0;
    var z0 = textureLoad(sceneDepth, q0 - ao_origin(), 0).r;
    var t1 = v1;
    var z1 = textureLoad(sceneDepth, q1 - ao_origin(), 0).r;
    var t2 = v2;
    var z2 = textureLoad(sceneDepth, q2 - ao_origin(), 0).r;
    for (var i = -3; i <= 3; i++) {
        let offset = at + axis * i;
        let spatial = exp2(-f32(i * i) * 0.32);
        let edge = clamp(offset + axis * 3, vec2i(0), limit);
        let t3 = stripe_signal(edge, vertical);
        let z3 = textureLoad(sceneDepth, edge - ao_origin(), 0).r;
        sum0 = filter_tap(sum0, c0, t0, clamp(offset, vec2i(0), limit), z0, spatial);
        sum1 = filter_tap(sum1, c1, t1, clamp(offset + axis, vec2i(0), limit), z1, spatial);
        sum2 = filter_tap(sum2, c2, t2, clamp(offset + axis * 2, vec2i(0), limit), z2, spatial);
        sum3 = filter_tap(sum3, c3, t3, edge, z3, spatial);
        t0 = t1;
        z0 = z1;
        t1 = t2;
        z1 = z2;
        t2 = t3;
        z2 = z3;
    }
    return vec4f(filter_value(sum0, c0), filter_value(sum1, c1),
                 filter_value(sum2, c2), filter_value(sum3, c3));
}

)wgsl" : R"wgsl(
    // As in the scalar Adreno pass, keep one sum in flight and
    // index cached samples. All four receivers use the same ten taps.
    let values = array<vec4f, 10>(v0, v1, v2, v3, v4, v5, v6, v7, v8, v9);
    var result = vec4f(1);
    for (var j = 0; j < 4; j++) {
        let receiverAt = at + axis * j;
        let receiver = stripe_center(clamp(receiverAt, vec2i(0), limit), values[j + 3]);
        var pair = vec2f(0);
        for (var i = -3; i <= 3; i++) {
            let spatial = exp2(-f32(i * i) * 0.32);
            let q = clamp(receiverAt + axis * i, vec2i(0), limit);
            pair = filter_tap(pair, receiver, values[j + i + 3], q,
                              textureLoad(sceneDepth, q, 0).r, spatial);
        }
        result[j] = filter_value(pair, receiver);
    }
    return result;
}

)wgsl";
    shader += R"wgsl(
@fragment fn fs_blur_x(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    return group_filter(pixel.xy, vec2i(1, 0));
}
@fragment fn fs_blur_y(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    return group_filter(pixel.xy, vec2i(0, 1));
}
)wgsl";
} else {
shader += R"wgsl(
fn blur(pixel: vec2f, axis: vec2i) -> vec4f {
    let at = vec2i(pixel) + ao_origin();
    let value = signal_at(at);
)wgsl";
// Keep compatibility devices free of dynamically indexed sample arrays.
// Test both sides together and reuse the center. Only an exactly empty
// seven-tap kernel can bypass the original bilateral math below.
if (compatibility) shader += R"wgsl(
    // BEGIN SCALAR ZERO-SIGNAL CHECK
    if (value.r == 1.0) {
        let limit = vec2i(p.sizes.zw) - 1;
        var unshaded = true;
        for (var i = 1; i <= 3; i++) {
            let a = clamp(at - axis * i, vec2i(0), limit);
            let b = clamp(at + axis * i, vec2i(0), limit);
            unshaded = unshaded & (signal_at(a).r == 1.0) &
                                  (signal_at(b).r == 1.0);
        }
        if (unshaded) { return value; }
    }
    // END SCALAR ZERO-SIGNAL CHECK
)wgsl";
if (!compatibility) shader += R"wgsl(
    // No weighting can turn seven zero obscurance samples into a shadow.
    // Keep the exact kernel and precision, but avoid depth reconstruction and
    // bilateral geometry over unshaded regions (usually most of the board).
    var samples: array<vec4f,7>;
    var anyShading = false;
    for (var i = -3; i <= 3; i++) {
        let q = clamp(at + axis * i, vec2i(0), vec2i(p.sizes.zw) - 1);
        samples[i+3] = signal_at(q);
        anyShading = anyShading || samples[i+3].r != 1.0;
    }
    if (!anyShading) { return value; }
)wgsl";
shader += R"wgsl(
    let uv = ao_uv(at);
)wgsl";
// On the reduced grid the center is already the clamped depth texel.
// Preserve the snapped UV for the clip test and all weighting below.
shader += reducedDepth ? R"wgsl(
    let z = select(0.0, textureLoad(sceneDepth, at - ao_origin(), 0).r, inside(uv));
)wgsl" : R"wgsl(
    let z = linear_depth(uv);
)wgsl";
shader += R"wgsl(
    let center = filter_center(at, uv, z, value);
    var pair = vec2f(0);
    for (var i = -3; i <= 3; i++) {
        let q = clamp(at + axis * i, vec2i(0), vec2i(p.sizes.zw) - 1);
)wgsl";
shader += compatibility ? R"wgsl(        let sample = signal_at(q);
)wgsl" : R"wgsl(        let sample = samples[i+3];
)wgsl";
shader += R"wgsl(
        let suv = ao_uv(q);
        let sz = linear_depth(suv);
        let spatial = exp2(-f32(i * i) * 0.32);
        pair = filter_tap(pair, center, sample, filter_texel(q, suv), sz, spatial);
    }
    return vec4f(filter_value(pair, center), value.gba);
}

@fragment fn fs_blur_x(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    return blur(pixel.xy, vec2i(1, 0));
}
@fragment fn fs_blur_y(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    return blur(pixel.xy, vec2i(0, 1));
}

)wgsl";
}
shader += R"wgsl(
@fragment fn fs_composite(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    let uv = pixel.xy / p.sizes.xy;
)wgsl";
if (compatibility && !wholeView) shader += R"wgsl(
    let z = linear_depth(uv);
    if (z == 0.0) { return vec4f(0,0,0,1); }
)wgsl";
shader += R"wgsl(
    // Native-resolution GTAO is already filtered at the exact receiver pixel.
    // Do not soften its edges with a redundant bilinear reconstruction.
    if (all(p.sizes.xy == p.sizes.zw)) {
)wgsl";
if (!compatibility || wholeView) shader += R"wgsl(
        let z = linear_depth(uv);
        if (z == 0.0) { return vec4f(0,0,0,1); }
)wgsl";
shader += R"wgsl(
        return foliage_visibility(pixel.xy,signal_at(vec2i(pixel.xy)).r);
    }
    let at = uv * p.sizes.zw - 0.5;
    let base = vec2i(floor(at));
    let fraction = fract(at);
)wgsl";
// Four fixed taps, not dynamically indexed private arrays. Keep the original
// tap order and arithmetic while avoiding mobile compiler array spills.
for (int i = 0; i < 4; ++i) {
    const auto n = std::to_string(i);
    shader += "    let q" + n + " = clamp(base + vec2i(" + std::to_string(i % 2) + "," +
              std::to_string(i / 2) + "),vec2i(0),vec2i(p.sizes.zw)-1);\n";
    shader += "    let s" + n + " = signal_at(q" + n + ");\n";
}
shader += R"wgsl(
    let anyShading = s0.r < 1.0 || s1.r < 1.0 || s2.r < 1.0 || s3.r < 1.0;
    // A zero signal cannot contribute after any bilateral weighting. Avoid
    // eight normal-depth taps, four neighbor-depth taps and foliage sampling
    // over the large unoccluded parts of the board. No threshold/quality loss.
    if (!anyShading) { return vec4f(0,0,0,1); }
)wgsl";
if (wholeView) shader += R"wgsl(
    // Preserve every foreground edge. A covered pixel never receives AO.
    let maskAt = clamp(vec2i(pixel.xy), vec2i(0), vec2i(textureDimensions(foliageColor)) - 1);
    let mask = textureLoad(foliageColor, maskAt, 0);
    if (mask.a > 0.0) { return vec4f(0,0,0,1); }
    let foreground = mask.rgb;
    // A full view has no camera offset or clipped texels. The receiver
    // under this pixel is one of the four clamped taps, even on the border.
    let receivers = vec4f(textureLoad(sceneDepth, q0, 0).r, textureLoad(sceneDepth, q1, 0).r,
                          textureLoad(sceneDepth, q2, 0).r, textureLoad(sceneDepth, q3, 0).r);
    let nearest = clamp(vec2i(uv * p.sizes.zw), vec2i(0), vec2i(p.sizes.zw) - 1);
    let z = select(select(receivers.x, receivers.y, nearest.x == q1.x),
                   select(receivers.z, receivers.w, nearest.x == q1.x), nearest.y == q2.y);
    if (z == 0.0) { return vec4f(0,0,0,1); }
)wgsl";
else if (!compatibility) shader += R"wgsl(
    let z = linear_depth(uv);
    if (z == 0.0) { return vec4f(0,0,0,1); }
)wgsl";
if (reducedDepth) {
    // The receiver is the full-resolution pixel on the surface of the reduced
    // texel under it: the view ray through this pixel intersected with that
    // texel's tangent plane (its depth and GTAO's normal, carried in .gba).
    // Pairing the full-size UV with the texel's raw depth put the receiver off
    // the surface (every weight zero, no visible AO); snapping it to the texel
    // centre made AO edges blocky at the shading resolution. The plane keeps
    // full-size edge placement with no full-size depth read. A grazing plane
    // falls back to the texel depth.
    shader += R"wgsl(
    let texelUv = depth_uv(uv);
)wgsl";
    shader += wholeView ? R"wgsl(
    let src = nearest;
)wgsl" : R"wgsl(
    let src = clamp(vec2i(texelUv * p.sizes.zw), vec2i(0), vec2i(p.sizes.zw) - 1);
)wgsl";
    shader += R"wgsl(
    let normal = select(select(s0, s1, src.x == q1.x), select(s2, s3, src.x == q1.x), src.y == q2.y).gba;
    let ray = position(uv, 1.0);
    let facing = dot(normal, ray);
    let planeZ = dot(normal, position(texelUv, z)) / select(1.0, facing, abs(facing) > 1e-4);
    let center = position(uv, select(z, clamp(planeZ, z * 0.5, z * 2.0), abs(facing) > 0.05));
)wgsl";
} else shader += R"wgsl(
    let center = position(uv, z);
    let normal = surface_normal(uv, z, vec2f(1));
)wgsl";
shader += R"wgsl(
    // Validate BOTH surfaces at silhouettes, including mobile upsampling.
    if (dot(normal, normal) < 0.5) { return vec4f(0,0,0,1); }
    var weighted = 0.0;
    var total = 0.0;
    // Symmetric bilinear reconstruction of the already-denoised signal.
    // The blur preserves each unit normal or the zero sentinel. The
    // direction test below already gives a zero normal zero weight.
    for (var y = 0; y <= 1; y++) {
        for (var x = 0; x <= 1; x++) {
            let q = clamp(base + vec2i(x,y),vec2i(0),vec2i(p.sizes.zw)-1);
            let sample = select(select(s0,s1,x==1),select(s2,s3,x==1),y==1);
            let suv = ao_uv(q);
)wgsl";
// On the reduced grid the clamped AO coordinate already addresses the
// corresponding R32 texel. Keep the same snapped UV and half-open coverage
// test for clipping and for the tangent-plane weights.
if (wholeView) shader += R"wgsl(
            let sz = select(select(receivers.x, receivers.y, x == 1),
                            select(receivers.z, receivers.w, x == 1), y == 1);
)wgsl";
else shader += reducedDepth && !attachmentDepth ? R"wgsl(
            let sz = select(0.0, textureLoad(sceneDepth, q - ao_origin(), 0).r, inside(suv));
)wgsl" : R"wgsl(
            let sz = linear_depth(suv);
)wgsl";
shader += R"wgsl(
            let weight = mix(vec2f(1) - fraction, fraction, vec2f(f32(x), f32(y)));
            let other = position(suv, sz);
            let w = weight.x * weight.y * surface_weight(center, other, normal) *
                    surface_weight(other, center, sample.gba) *
                    smoothstep(0.8, 0.95, dot(normal, sample.gba)) *
                    select(0.0, 1.0, sz > 0.0);
            weighted += (1.0 - sample.r) * w;
            total += w;
        }
    }
    // Fade unsupported subpixels to original lighting instead of magnifying
    // a tiny surviving weight into a dark jagged silhouette.
    let visibility = 1.0 - weighted / max(total, 1e-6) * smoothstep(0.0, 0.35, total);
)wgsl";
shader += wholeView ? R"wgsl(
    return vec4f(foreground*(1.0-visibility),visibility);
}
)wgsl" : R"wgsl(
    return foliage_visibility(pixel.xy,visibility);
}
)wgsl";
shader += ambient_occlusion_denoise_shader();
// Reduced prepared depth (mp6_ao_reduced_depth): the R32 target is sizes.zw.
// Preparation picks the full-resolution texel under each reduced pixel's
// center; every later depth read and texel snap uses the reduced grid, and
// normals step one reduced texel so they never difference a texel with itself.
if (reducedDepth) {
    const auto replace_once = [&](const std::string &from, const std::string &to) {
        const auto at = shader.find(from);
        assert(at != std::string::npos);
        if (at != std::string::npos) shader.replace(at, from.size(), to);
    };
    replace_once("let at = clamp(vec2i(uv * p.sizes.xy), vec2i(0), vec2i(p.sizes.xy) - 1);",
                 "let at = clamp(vec2i(uv * p.sizes.zw), vec2i(0), vec2i(p.sizes.zw) - 1);");
    replace_once("surface_normal(uv, z, max(vec2f(1), ceil(p.sizes.xy / p.sizes.zw)))", "surface_normal(uv, z, p.sizes.xy / p.sizes.zw)");
}
// MP6_AO_DEBUG_VIEW=1: the composite writes AO visibility itself (white =
// unshaded) instead of shading the scene, for inspecting the AO term alone.
if (debugView) {
    const auto replace_all = [&](const std::string &from, const std::string &to) {
        for (size_t at = 0; (at = shader.find(from, at)) != std::string::npos; at += to.size())
            shader.replace(at, from.size(), to);
    };
    replace_all("return vec4f(0,0,0,1);", "return vec4f(1,1,1,0);");
    replace_all("return vec4f(foreground*(1.0-visibility),visibility);", "return vec4f(vec3f(visibility),0.0);");
}
return shader;
}
