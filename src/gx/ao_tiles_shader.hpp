#pragma once

namespace mp6::ao {

// Current-frame R32 comparison and the vertex stage for the three AO passes.
// Keep the projection bound in sync with ambient_occlusion_shader.hpp.
inline constexpr char tileShader[] = R"wgsl(
// Each instance is a changed rectangle within one 16x16 tile.
// A zero word draws nothing. The full-screen sentinel uses only the X
// half, impossible for a tile (a nonempty tile marks both axes).
struct Params {
    projection: vec4f,
    viewport: vec4f,
    scissor: vec4f,
    depth: vec4f,
    sizes: vec4f,
};
struct Previous {
    inputs: array<vec4u, 5>,
    depths: array<vec4u>,
};
@group(0) @binding(0) var<uniform> p: Params;
@group(0) @binding(1) var depth: texture_2d<f32>;
@group(0) @binding(2) var<storage, read_write> previous: Previous;
@group(0) @binding(3) var<storage, read_write> tiles: array<atomic<u32>>;
@group(0) @binding(4) var<storage, read> retained: array<u32>;
var<workgroup> closest: atomic<u32>;
var<workgroup> affected: atomic<u32>;
var<workgroup> regions: array<atomic<u32>, 9>;
// Low/high halves record the changed columns/rows within this 16x16 tile.
var<workgroup> changedAxes: atomic<u32>;
var<workgroup> invalidate: atomic<u32>;

// The GTAO distance test rejects |delta.z| >= 64. Two depths that can
// interact therefore occupy the same or adjacent 70-unit slices. Combine
// all distant receivers in the last slice. This can only add work.
fn depth_slice(d: f32) -> u32 {
    let index = u32(min(31.0, d / 70.0));
    return select(0u, 1u << index, d > 0.0);
}

fn projected_reach(z: f32) -> vec2f {
    let projected = 64.0 / (2.0 * z * p.projection.x) * p.viewport.zw / vec2f(p.projection.y, 1.0);
    return min(projected, vec2f(0.08)) * p.sizes.zw * 0.94;
}

// Each half-word marks two-pixel strips along one axis, from -4
// through 19. Keep the extra border until the vertex stage removes
// the support of any blur that has not yet run. A full mark stays
// full even if a concurrent workgroup ORs in a smaller rectangle.
fn mark(i: u32) {
    atomicStore(&tiles[i], 0x0fff0fffu);
}

@compute @workgroup_size(8, 8)
fn cs_mark(@builtin(workgroup_id) group: vec3u,
           @builtin(local_invocation_id) local: vec3u,
           @builtin(local_invocation_index) index: u32) {
    // Some Vulkan paths leave shared atomics from a previous workgroup.
    // Reset them before any invocation contributes to this reduction.
    if (index < 9u) { atomicStore(&regions[index], 0u); }
    if (index == 0u) {
        atomicStore(&closest, 0u);
        atomicStore(&affected, 0u);
        atomicStore(&changedAxes, 0u);
        atomicStore(&invalidate, 0u);
    }
    workgroupBarrier();
    let size = vec2u(p.sizes.zw);
    let grid = (size + 15u) / 16u;
    // One invocation compares all non-depth inputs. The sizes are nonzero,
    // so the zero-initialized buffer always requests a full first redraw.
    if (all(group.xy == vec2u(0u)) && index == 0u) {
        let input = array<vec4u, 5>(bitcast<vec4u>(p.projection),bitcast<vec4u>(p.viewport),
                                    bitcast<vec4u>(p.scissor),bitcast<vec4u>(p.depth),bitcast<vec4u>(p.sizes));
        for (var i = 0u; i < 5u; i++) {
            if (any(previous.inputs[i] != input[i])) {
                atomicStore(&invalidate, 1u);
                previous.inputs[i] = input[i];
            }
        }
    }
    let start = group.xy * 16u + local.xy * 2u;
    // Each invocation owns four texels. Pad out the final tile in
    // the history only, so workgroup lanes can read consecutive vectors.
    // Replicate the last row/column for incomplete quads. Any extra
    // changed cells in the padding only widen the conservative bounds.
    let slot = (group.y * grid.x + group.x) * 64u + index;
    let old = previous.depths[slot];
    let edge = vec2i(size) - 1;
    let live = vec4f(
        textureLoad(depth, min(edge, vec2i(start)), 0).r,
        textureLoad(depth, min(edge, vec2i(start) + vec2i(1, 0)), 0).r,
        textureLoad(depth, min(edge, vec2i(start) + vec2i(0, 1)), 0).r,
        textureLoad(depth, min(edge, vec2i(start) + vec2i(1, 1)), 0).r);
    let now = bitcast<vec4u>(live);
    let slices = vec4u(depth_slice(live.x), depth_slice(live.y), depth_slice(live.z), depth_slice(live.w));
    let samples = slices.x | slices.y | slices.z | slices.w;
    let change = old != now;
    if (any(change)) {
        previous.depths[slot] = now;
        let past = bitcast<vec4f>(old);
        let was = vec4u(depth_slice(past.x), depth_slice(past.y), depth_slice(past.z), depth_slice(past.w));
        let bits = select(vec4u(0), was | slices, change);
        atomicOr(&affected, bits.x | bits.y | bits.z | bits.w);
        let before = select(vec4u(0), ~old, change & (old != vec4u(0)));
        let after = select(vec4u(0), ~now, change & (now != vec4u(0)));
        let near = max(before, after);
        atomicMax(&closest, max(max(near.x, near.y), max(near.z, near.w)));
        let x = 1u << (local.x * 2u);
        let y = 1u << (local.y * 2u + 16u);
        let flags = select(vec4u(0), vec4u(x | y, (x << 1u) | y, x | (y << 1u), (x | y) << 1u), change);
        atomicOr(&changedAxes, flags.x | flags.y | flags.z | flags.w);
    }
    let base = grid.x * grid.y;
    // Store receiver slices after the draw flags for the next frame.
    // A tile can also read AO from up to three pixels outside its edges
    // during the two filters. Partition into 4/8/4 on each axis, then
    // share the outer strips and corners with their respective neighbors.
    let outer = select(vec2u(0), vec2u(2), local.xy >= vec2u(6));
    let zone = select(vec2u(1), outer, (local.xy < vec2u(2)) | (local.xy >= vec2u(6)));
    atomicOr(&regions[zone.y * 3u + zone.x], samples);
    workgroupBarrier();
    if (index < 9u) {
        let offset = vec2u(index % 3u, index / 3u);
        let xy = group.xy + offset - 1u;
        var band = atomicLoad(&regions[index]);
        if (offset.x == 1u) {
            band |= atomicLoad(&regions[index - 1u]) | atomicLoad(&regions[index + 1u]);
        }
        if (offset.y == 1u) {
            band |= atomicLoad(&regions[index - 3u]) | atomicLoad(&regions[index + 3u]);
        }
        if (index == 4u) {
            band |= atomicLoad(&regions[0]) | atomicLoad(&regions[2]) |
                    atomicLoad(&regions[6]) | atomicLoad(&regions[8]);
        }
        if (all(xy < grid)) {
            atomicOr(&tiles[base + xy.y * grid.x + xy.x], band);
        }
    }
    if (atomicLoad(&invalidate) != 0u) {
        for (var t = index; t < grid.x * grid.y; t += 64u) {
            mark(t);
        }
        return;
    }
    let bits = atomicLoad(&closest);
    if (bits == 0u) { return; }
    let changedDepths = atomicLoad(&affected);
    let volume = changedDepths | (changedDepths << 1u) | (changedDepths >> 1u);
    // A changed tap can raise a horizon only within gtaoRadius (64 world
    // units). Bound both its old and new influence at the closest possible
    // receiver, rounding out by one world unit. fs_ao's largest jittered
    // distance is (3.875/4)^2 < 0.94 times the projected radius. Its
    // direction is a unit vector, so the probes stay inside an ellipse.
    // On a grid no larger than the picture, minStep adds at most 1.3
    // texels per axis. With nearest-texel snapping this stays below
    // two, also the normal stencil's reach. Add three for the bilateral
    // blur on each axis and a quarter texel of rounding allowance.
    let z = max(0.0001, bitcast<f32>(~bits) - 65.0);
    let reach = projected_reach(z);
    let pad = vec2f(5.25);
    let extent = vec2i(ceil((reach + pad) / 16.0));
    let flags = atomicLoad(&changedAxes);
    let bounds = vec2u(flags & 65535u, flags >> 16u);
    let low = vec2f(countTrailingZeros(bounds));
    let high = vec2f(31u - countLeadingZeros(bounds));
    let lo = vec2u(max(vec2i(0), vec2i(group.xy) - extent));
    let hi = min(grid, group.xy + vec2u(extent) + 1u);
    let span = hi - lo;
    for (var t = index; t < span.x * span.y; t += 64u) {
        let xy = lo + vec2u(t % span.x, t / span.x);
        // Compare the nearest corners/edges of the two rectangles in
        // ellipse space. Keep a small extra allowance for float rounding.
        let origin = (vec2f(xy) - vec2f(group.xy)) * 16.0;
        let delta = max(vec2f(0), max(low - (origin + 15.0), origin - high) - pad);
        // Unchanged receivers have their previous depths. Use the
        // nearest possible one to bound the projection. Changed receivers
        // mark their own normals and filter support even with no overlap.
        let targetId = xy.y * grid.x + xy.x;
        let sharedDepth = retained[base + targetId] & volume;
        var halfWidth = vec2f(0.0);
        if (sharedDepth != 0u) {
            let lower = max(z, f32(countTrailingZeros(sharedDepth)) * 70.0 - 1.0);
            let candidate = max(vec2f(0.001), projected_reach(lower));
            let d = delta / candidate;
            if (dot(d, d) > 1.001) { continue; }
            halfWidth = candidate * sqrt(max(vec2f(0.0), vec2f(1.002) - d.yx * d.yx));
        } else if (any(delta > vec2f(0.0))) {
            continue;
        }
        let left  = low  - origin - pad - halfWidth - 0.05;
        let right = high - origin + pad + halfWidth + 0.05;
        let first = vec2u(clamp(ceil(left) + 4.0, vec2f(0.0), vec2f(23.0))) >> vec2u(1u);
        let last = vec2u(clamp(right + 4.0, vec2f(0.0), vec2f(23.0))) >> vec2u(1u);
        // OR both ends. First and last set bits give the union bounds
        // even if many unrelated inputs reach this tile.
        let bands = (vec2u(1u) << first) | (vec2u(1u) << last);
        atomicOr(&tiles[targetId], bands.x | (bands.y << 16u));
    }
}

// Work backwards from the final filter. The AO pass needs no blur
// border. The horizontal pass needs it on X and the last pass on both.
fn window(vertex: u32, id: u32, packed: u32, shrink: vec2i, span: vec2u) -> vec4f {
    if (packed == 0u) { return vec4f(0, 0, 0, 1); }
    let corner = vec2u(vertex & 1u, vertex >> 1u);
    if (packed == 1u) {
        return vec4f(vec2f(corner) * vec2f(2, -2) + vec2f(-1, 1), 0, 1);
    }
    let size = vec2u(p.sizes.zw);
    let columns = (size.x + 15u) / 16u;
    let tile = vec2u(id % columns, id / columns);
    let bits = vec2u(packed & 65535u, packed >> 16u);
    let first = vec2i(countTrailingZeros(bits)) * 2 - 4 + shrink;
    let last = vec2i(vec2u(32u) - countLeadingZeros(bits)) * 2 - 4 - shrink;
    let low = max(first, vec2i(0));
    let high = max(low, min(last, vec2i(16)));
    // Round the changed rectangle out to whole output texels only
    // after applying the filter border in the original pixel grid.
    if (any(high <= low)) { return vec4f(0, 0, 0, 1); }
    let delta = vec2u(select(low, high, corner != vec2u(0u)));
    let edge = min(size, tile * 16u + delta);
    let outputSize = (size + span - 1u) / span;
    let xy = vec2f((edge + corner * (span - 1u)) / span) / vec2f(outputSize);
    return vec4f(xy * vec2f(2, -2) + vec2f(-1, 1), 0, 1);
}

@vertex fn vs_ao(@builtin(vertex_index) vertex: u32, @builtin(instance_index) id: u32,
                   @location(0) packed: u32) -> @builtin(position) vec4f {
    return window(vertex, id, packed, vec2i(3, 3), vec2u(1));
}

@vertex fn vs_blur_x(@builtin(vertex_index) vertex: u32, @builtin(instance_index) id: u32,
                   @location(0) packed: u32) -> @builtin(position) vec4f {
    return window(vertex, id, packed, vec2i(0, 3), vec2u(1));
}

@vertex fn vs_blur_y(@builtin(vertex_index) vertex: u32, @builtin(instance_index) id: u32,
                   @location(0) packed: u32) -> @builtin(position) vec4f {
    return window(vertex, id, packed, vec2i(0, 0), vec2u(1));
}

@vertex fn vs_group_x(@builtin(vertex_index) vertex: u32, @builtin(instance_index) id: u32,
                   @location(0) packed: u32) -> @builtin(position) vec4f {
    return window(vertex, id, packed, vec2i(0, 3), vec2u(4, 1));
}

@vertex fn vs_group_y(@builtin(vertex_index) vertex: u32, @builtin(instance_index) id: u32,
                   @location(0) packed: u32) -> @builtin(position) vec4f {
    return window(vertex, id, packed, vec2i(0, 0), vec2u(1, 4));
}
)wgsl";

} // namespace mp6::ao
