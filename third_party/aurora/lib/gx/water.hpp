#pragma once

#include <string_view>

namespace aurora::gx {
// Evaluate light on the original GX water surface. Keep authored reflection,
// foam, refraction and shadow detail in the incoming color.
inline constexpr std::string_view kWaterShader = R"wgsl(
// Profile IDs are part of the GX command stream and the pipeline key.
// test_water_gpu checks these values against aurora/gx_water.h.
const WATER_HARBOR = 1u;
const WATER_BARRELS = 2u;
const WATER_PIER = 3u;
const WATER_FALLS = 4u;
const WATER_CAVE = 5u;
const WATER_RAPIDS = 6u;
const WATER_BASIN = 7u;
const WATER_UNDERWATER = 8u;
const WATER_BAY = 9u;
const WATER_MENU = 10u;
const WATER_STREAM = 11u;
const WATER_POND = 12u;
const WATER_RACE = 13u;
const WATER_SEA = 14u;
const WATER_SLIDE = 15u;
const WATER_MOON = 16u;
const WATER_FLUME = 17u;
const WATER_BROOK = 18u;
const WATER_BEACH = 19u;
const WATER_CASCADE = 20u;
const WATER_RIVER_FOAM = 21u;
const WATER_SPRING = 22u;
const WATER_SPOUT = 23u;
const rapidsSpeed = 1110.;
const waterShallow = waterProfile == WATER_HARBOR || waterProfile == WATER_BARRELS ||
                     waterProfile == WATER_PIER || waterProfile == WATER_FALLS ||
                     waterProfile == WATER_POND || waterProfile == WATER_RACE;

// Return coordinates relative to a hull in its own heading.
fn water_hull(p: vec2f, hull: vec4f) -> vec2f {
    let d = p - hull.xy;
    return vec2f(dot(d, vec2f(hull.w, -hull.z)), dot(d, hull.zw));
}

// Distance to the nearest crane boat and pile. The piles in the original
// harbour stand on a 400-unit grid, with several gaps for open channels.
fn water_harbor(p: vec2f, dt: f32, distortion: vec2f) -> vec3f {
    let cell = clamp(round(p * .0025), vec2f(-4.), vec2f(4.));
    // Avoid indexing a private array for each fragment on mobile.
    let side = select(257u, 1u, cell.y == 0. || cell.y == 1.);
    let middle = select(side, 256u, cell.y == 3.);
    let row = select(select(middle, 477u, cell.y == -4.), 79u, cell.y == 4.);
    let occupied = row & (1u << u32(cell.x + 4.));
    let delta = p - cell * 400.;
    var d = 1e4;
    var mirror = 0.;
    if (occupied != 0u) {
        d = length(delta) - 80.;
        mirror = 1. - smoothstep(45.,110.,length(delta + distortion));
    }
    var wash = 0.;
    for (var i = 0u; i < 4u; i++) {
        let speed = water_contact(4u+i);
        let hull = water_contact(i) + speed * dt;
        let deltaHull = p - hull.xy;
        // No wake can reach beyond the 182-unit stern, 100-unit beam
        // radius and 185-unit margin. Allow for a shortened heading on
        // interpolated turns (squared length must exceed .5 below).
        if (max(abs(deltaHull.x), abs(deltaHull.y)) > 661.) { continue; }
        let q = water_hull(p, hull);
        let tip = max(abs(q.y + 3.5) - 178.5, 0.);
        let edge = length(vec2f(q.x, tip)) - 100.;
        if (edge < min(d, 185.) && dot(hull.zw,hull.zw) > .5) {
            d = edge;
            let reflected = water_hull(p + distortion, hull);
            let end = max(0., abs(reflected.y + 8.) - 169.);
            mirror = 1. - smoothstep(70.,130.,length(vec2f(reflected.x,end)));
            let v = length(speed.xy);
            let behind = dot(hull.xy - p, speed.xy) / max(v, 1.);
            wash = smoothstep(120.,260.,behind) * smoothstep(.8,8.,v);
        }
    }
    return vec3f(d, mirror, wash);
}

fn water_block_distance(p: vec2f, encoded: vec4f) -> vec4f {
    // Each lane contains a pair of 12-bit half-unit coordinates. An empty
    // lane decodes to (-1024,-1024), well outside the playable circle.
    let z = floor(encoded / 4096.);
    let dx = (encoded - z * 4096.) * .5 - (1024. + p.x);
    let dz = z * .5 - (1024. + p.y);
    return dx * dx + dz * dz;
}

fn water_barrels(p: vec2f) -> f32 {
    // Only the contacts whose foam can reach this tile. A crowded tile
    // uses the full search so no ring is lost.
    let cell = vec2u(clamp(floor(p / 184. + 3.), vec2f(0.), vec2f(5.)));
    let nearby = water_contact(16u + cell.y * 6u + cell.x);
    if (nearby.x == 0.) { return 1e4; }
    if (nearby.x > 0.) {
        let d = water_block_distance(p, nearby);
        return sqrt(min(min(d.x, d.y), min(d.z, d.w))) - 59.;
    }
    // Four adjacent 276-unit blocks cover a radius of 138 units even at
    // a boundary. Read each block once and reduce its four cells together.
    let tile = vec2u(clamp(floor(p / 276. + 1.5), vec2f(0.), vec2f(2.)));
    let i = tile.y * 4u + tile.x;
    let a = min(water_block_distance(p, water_contact(i)), water_block_distance(p, water_contact(i + 1u)));
    let b = min(water_block_distance(p, water_contact(i + 4u)), water_block_distance(p, water_contact(i + 5u)));
    let d = min(a,b);
    return sqrt(min(min(d.x, d.y), min(d.z, d.w))) - 59.;
}

fn water_rounded(q: vec2f, radius: f32) -> f32 {
    let b = q + radius;
    return length(max(b, vec2f(0.))) + min(max(b.x, b.y), 0.) - radius;
}

// Folding the waterfall into the river gives moving platforms a continuous
// waterline on both surfaces. The fixed banks stop at the lip of the falls.
fn water_platforms(pos: vec3f, dt: f32) -> f32 {
    let river = vec2f(pos.x, select(pos.z, 200. - pos.y, pos.y < -50.));
    var closest = 1e4;
    for (var i = 0u; i < 12u; i++) {
        let raft = water_contact(i);
        if (raft.z == .0) { break; }
        if (abs(river.y - raft.y) > abs(raft.w) + 112.) { continue; }
        let q = river - (raft.xy + water_contact(i+12u).xy * dt);
        if (raft.z < 0.) {
            // dri07/dri08 each pivot half way down a half-disc. The cut
            // edges face each other and can drift apart independently.
            let along = q.y * sign(raft.w) + abs(raft.w) - 13.;
            let arc = length(vec2f(q.x, along)) + raft.z;
            closest = min(closest, max(arc, -along));
        } else {
            closest = min(closest, water_rounded(abs(q) - raft.zw, min(17., raft.w)));
        }
    }
    return closest;
}

fn water_log_raft(p: vec2f, origin: vec2f, yaw: vec2f) -> f32 {
    let q = abs(water_hull(p, vec4f(origin,yaw))) - vec2f(277.,300.);
    return water_rounded(q, 28.);
}

fn water_raft(p: vec2f, dt: f32) -> f32 {
    let raft = water_contact(0) + dt * water_contact(4);
    // The water draw carries its recorded transform. Translate into the
    // replayed frame before comparing it with the independently moving raft.
    let q = abs(water_hull(p + dt * water_contact(5).xy, raft));
    let d = water_rounded(vec2f(abs(q.x - 350.) - 84., q.y - 443.), 54.);
    return select(1e4, d, dot(raft.zw, raft.zw) > .5);
}

// Mirror the two rows of violet lanterns across the river plane.
// Each entry is a pair of banks in the scrolling course's coordinates.
fn water_lantern_offset(p: vec2f) -> vec2f {
    let pair = array<vec2f,6>(vec2f(-7500.,-4750.), vec2f(-7183.,-4971.),
                              vec2f(-7250.,-4959.), vec2f(-7322.,-4825.),
                              vec2f(-7433.,-4636.), vec2f(-7500.,-4500.));
    let row = clamp(round((p.y - 14166.) * .001), 0., 5.);
    let dx = abs(pair[u32(row)] - p.x);
    return vec2f(min(dx.x, dx.y), p.y - 14166. - row * 1000.);
}

fn water_lanterns(local: vec2f, view: vec3f, slope: vec2f, streak: f32) -> vec3f {
    let hit = local - view.xz * (385. / max(view.y, 10.));
    let water = hit + slope * vec2f(1380., 2550.);
    let uv = water_lantern_offset(water) / vec2f(228.,385.);
    let d = dot(uv,uv);
    let glow = 1. / (1. + d * 1.55);
    return (vec3f(.34,.11,.48) * glow + vec3f(.70,.58,.82) * glow * glow) * (.54 + .97 * streak);
}

// Evaluate the distance on the actual water plane. The animated cutouts
// on Treetop and the funnel in Blooper Scooper cover the same pixels as
// their underlying sheets. Project along the viewing ray before lookup.
fn water_slice(p: vec2f, k: u32) -> vec2f {
    return (clamp(p, vec2f(0.), vec2f(1.)) + vec2f(f32(k & 1u), f32(k >> 1u))) * .5;
}

// R stores the contact distance. GBA stores the nearest bank's pigment.
// Let reflected colour reach beyond the foam and fade before the last texel.
fn water_bank_sample(texel: vec4f, scale: f32, bias: f32) -> vec4f {
    let edge = texel.r * scale + bias;
    let d = mix(min(3., edge), 3., smoothstep(.85, 1., texel.r));
    return vec4f(d, texel.gba);
}

fn water_bank(field: texture_2d<f32>, smp: sampler, world: vec3f, eye: vec4f, origin: f32, bank: vec4f) -> vec4f {
    var p = world.xz;
    if (waterProfile == WATER_BROOK || waterProfile == WATER_BASIN) {
        let level = select(0., -470., waterProfile == WATER_BROOK);
        let scale = (eye.y - level) / max(1., eye.y - world.y);
        p = mix(eye.xz, world.xz, scale);
    }
    if (waterProfile == WATER_CAVE || waterProfile == WATER_RAPIDS) {
        // Both operands are from the recorded transform. The course itself
        // already receives presentation interpolation via the GX matrices.
        p -= water_contact(1u).xy;
    }
    var uv = (p - bank.xy) * bank.z + .5;
    if (waterProfile == WATER_BASIN) {
        let dt = select(0., (eye.w - origin) * 60., origin >= 0.);
        let hulls = water_contact(0u);
        let height = hulls.xy + dt * hulls.zw;
        let h = select(0., select(height.y, height.x, p.x > 0.), p.x * p.y < 0.);
        let layer = clamp(h * .02 + 1., 0., 2.) + clamp((h - 50.) * .01, 0., 1.);
        let a = u32(layer);
        let d0 = textureSampleLevel(field, smp, water_slice(uv, a), 0.);
        var d = d0;
        if (fract(layer) > 0.) {
            let d1 = textureSampleLevel(field, smp, water_slice(uv, a + 1u), 0.);
            d = mix(d0, d1, fract(layer));
        }
        return water_bank_sample(d, bank.w * 2. / 3.25, 3. * smoothstep(150., 246., h));
    }
    if (waterProfile == WATER_BEACH) {
        // The sea rises about 22 units and sweeps across the sand. Keep
        // the foam on the actual wet edge and on the fixed wall behind it.
        let outside = abs(uv.x - .5) >= .25 || abs(uv.y - .5) >= .5;
        let edge = vec2f(uv.x - .25, uv.y);
        let wall = water_bank_sample(textureSampleLevel(field, smp, edge, 0.), bank.w / 3.25, 0.);
        let sand = textureSampleLevel(field, smp, edge + vec2f(.5, 0.), 0.);
        let depth = abs(world.y - (16. - 63.75 * sand.r)) * (1. / 8.45);
        let surf = vec4f(depth, sand.gba);
        let wet = select(wall, surf, depth < wall.x && sand.r < 1.);
        return select(wet, vec4f(3., 0., 0., 0.), outside);
    }
    var drop = 0.;
    if (waterProfile == WATER_STREAM) {
        // Two shelves of the same mesh. Keep the middle of the cascade
        // clear of either waterline, even when seen from the side.
        let upper = world.y > -1414.;
        uv.x += select(-.25, .25, upper);
        drop = abs(world.y - select(-1630., -1198., upper)) * (1. / 67.);
        drop += select(0., 3., abs(p.x - bank.x) * bank.z > .25);
    }
    if (waterProfile == WATER_FALLS) {
        // The waterfall leaves the vertical cliff behind at the lip.
        drop = 3. * smoothstep(95., 246., world.z);
    }
    return water_bank_sample(textureSampleLevel(field, smp, uv, 0.), bank.w / 3.25, drop);
}

// A narrow wet shadow holds the edge against the object. Let the outer
// wave break into streaks and flecks, keeping a strip of water between
// the two crests. Reuse the filtered slopes and curvature of this wave.
fn water_line(base: vec3f, distanceToEdge: f32, noise: f32, foam: f32, width: f32, night: f32) -> vec3f {
    let d = distanceToEdge / width;
    if (d >= 3.25) { return base; }
    let ripple = clamp(noise, -.51, .51);
    let crest = clamp(foam, -.66, .66);
    let edge = d + .74 * ripple - .30 * crest;
    let wet = 1. - smoothstep(-.08, .56, d);
    let shade = 1. - smoothstep(.18, 2.86, edge);
    let dark = base * (1. - .21 * shade - .23 * wet);
    let light = mix(vec3f(1.,.995,.956), vec3f(.64,.76,.84), night);
    let seafoam = mix(base, light, .46);
    let inner = smoothstep(.01,.29,d - .18 * ripple);
    let breakUp = smoothstep(-.38,.12,foam + .92 * ripple);
    let lip = inner * (1. - smoothstep(.36,.85,edge)) * (.29 + .59 * breakUp);
    let haze = (1. - smoothstep(.0,1.31,abs(edge - .74))) * (.33 + .24 * crest);
    let gap = abs(d - 1.52 + .97 * ripple - .52 * crest);
    let lace = (1. - smoothstep(.015,.29,gap)) * smoothstep(-.08,.24,foam - .68 * ripple);
    let spray = smoothstep(.27,.58,foam + .49 * ripple) * (1. - smoothstep(.23,1.14,abs(edge - 1.26)));
    let white = min(.91, lip + .72 * lace + .61 * spray);
    return mix(mix(dark, seafoam, haze), light, white);
}

// Approximate the two measured waterlines with a rounded stern and
// tapered bow. The reflection projects towards the eye, on the same
// surface as the animated shoreline and the game's original spray.
fn water_keel(q: vec2f, iron: bool) -> f32 {
    let side = abs(q.x) - select(183., 209., iron);
    let stern = select(-q.y - 454., -q.y - 366., iron);
    let bow = select(q.y - 323., q.y - 387., iron);
    let end = max(stern, bow);
    let radius = select(51., 176., bow > stern);
    let d = vec2f(side, end) + radius;
    return length(max(d, vec2f(0.))) + min(max(d.x,d.y), 0.) - radius;
}

fn water_ships(base: vec3f, p: vec2f, dt: f32, mirror: vec2f,
               noise: f32, foam: f32, night: f32) -> vec3f {
    var color = base;
    for (var i = 0u; i < 2u; i++) {
        let ship = water_contact(i) + dt * water_contact(4u+i);
        let delta = p - ship.xy;
        if (dot(delta,delta) > 1400. * 1400. || dot(ship.zw,ship.zw) < .5) { continue; }
        let d = water_keel(water_hull(p, ship), i == 1u);
        let reflection = water_keel(water_hull(p + mirror, ship), i == 1u);
        let dark = 1. - smoothstep(-36.,112.,reflection);
        let tint = select(vec3f(.27,.16,.085), vec3f(.15,.18,.32), i == 1u);
        color = mix(color, tint * (1. - .45 * night), .53 * dark);
        color = water_line(color, d, noise, foam, 65., night);
    }
    // The three red navigation buoys share a model on fixed dock hooks.
    if (all(abs(p - vec2f(1220.,3610.)) < vec2f(540.,390.))) {
        let d = min(distance(p, vec2f(888.,3797.)),
                min(distance(p, vec2f(1298.,3647.)),distance(p, vec2f(1548.,3422.))));
        color = water_line(color, d - 66., noise, foam, 32., night);
    }
    return color;
}

// Cross-stream / downstream coordinates in the scrolling course. Measured
// from the raft guide at the cave, island turns, and quarter bend at the
// exit. The two straight tangents meet the arc at the same travel distance.
fn water_rapids_path(local: vec2f) -> vec2f {
    let corner = local - vec2f(-3000., -5160.);
    let radius = 2490.;
    if (corner.y > 0.) {
        let z = local.y;
        let center = -5490. - 341. * smoothstep(-5050., -2690., z)
                   + 612. * smoothstep(-2690., 2350., z)
                   - 1215. * smoothstep(2350., 7560., z)
                   + 872. * smoothstep(7560., 10900., z)
                   - 517. * smoothstep(10900., 14300., z)
                   + 79. * smoothstep(14300., 18700., z);
        return vec2f(local.x - center, -corner.y);
    }
    if (corner.x >= 0.) {
        let offset = 386. * smoothstep(0., 5540., corner.x);
        return vec2f(corner.y + radius - offset, radius * 1.57079633 + corner.x);
    }
    return vec2f(radius - length(corner), radius * atan2(-corner.y, -corner.x));
}

// Inverse travel time for falling water, expressed in river units. A
// shorter phase gradient stretches a crest and accelerates it with depth.
fn water_fall_travel(height: f32) -> f32 {
    let h = max(0., height);
    return (2. * h) / (1. + sqrt(1. + h / 132.));
}

fn water_surface(original: vec3f, world: vec3f, eye: vec4f, params: vec4f, bank: vec4f) -> vec3f {
    let shore = bank.x;
    // Three incommensurate scales of the same filtered slope field.
    // Integer UV travel over the clock period makes wrapping invisible.
    let profile = waterProfile;
    var surface = world;
    if (profile == WATER_BASIN) {
        // The arena outside the whirlpool is a bowl. Intersect its view
        // ray with the play surface so the water meets the inner rings.
        let t = eye.y / max(eye.y - world.y, .01);
        surface = mix(eye.xyz, world, t);
    }
    // Treetop uses up to three animated cutouts above the base pond at
    // y = -510. Light them on the same ray so a reflection cannot jump
    // at a triangle boundary or where a cutout scrolls past the camera.
    if (profile == WATER_BROOK) {
        let t = (eye.y + 510.) / max(1.,eye.y - world.y);
        surface = mix(eye.xyz, world, t);
    }
    var plane = surface.xz;
    var current = vec2f(0.);
    let dt = select(0., (eye.w - params.z) * 60., params.z >= 0.);
    let scale = select(.00045, .000315, profile == WATER_BROOK) * params.y;
    if (profile == WATER_BAY) {
        // Native UVs add the accumulated offset. Apply it once, before
        // rotating the detail layers. Only the signed replay fraction
        // extrapolates between ticks. Ship and coast positions stay fixed.
        let offset = water_contact(2u);
        plane += offset.xy + dt * offset.zw;
    } else if (profile == WATER_FALLS) {
        // Platforms advance seven world units per 60 Hz tick. Match the
        // surface speed until the lip (z=250, y=-50), then turn down.
        let bend = world.z - world.y * smoothstep(100., 250., world.z);
        plane.y = select(bend, 300. + water_fall_travel(-50. - world.y), world.y < -50.);
        current.y = 420.;
    } else if (profile == WATER_CAVE || profile == WATER_RAPIDS) {
        plane = water_rapids_path(world.xz - water_contact(1u).xy);
        current.y = rapidsSpeed;
    } else if (profile == WATER_BASIN) {
        // Only the outer bowl is shaded here. Turn the wave field clockwise
        // with the inner rings at a slower rate, keeping the ship contacts
        // and shoreline fixed. Cartesian rotation has no angular seam.
        let angle = fract(eye.w * (32. / 1024.)) * 6.28318531;
        let c = cos(angle);
        let s = sin(angle);
        plane = vec2f(c * plane.x + s * plane.y, c * plane.y - s * plane.x);
    } else if (profile == WATER_STREAM) {
        // Follow the sandstone channel out from the two upstream falls.
        plane.x -= 1120. * (1. - smoothstep(-6460., -3550., world.z));
        current.y = 192.;
    } else if (profile == WATER_CASCADE) {
        let cliff = water_contact(0u);
        plane = vec2f(dot(world.xz, cliff.xy), water_fall_travel(cliff.z - world.y));
        current.y = 558.;
    } else if (profile == WATER_UNDERWATER) {
        plane.y = -world.y;
    } else if (profile == WATER_BROOK) {
        current.y = 43.;
    } else if (profile == WATER_BEACH) {
        // A small oscillation on top of the game's rising and falling tide.
        plane.x += 56. * sin(eye.w * (6.28318531 * 147. / 1024.));
    }
    let p = plane * scale;
    let V = normalize(eye.xyz - world);
    let phase = select(eye.w / 1024., 0., profile == WATER_BAY);
    let flow = current * (scale * 1024.);
    let crossFlow = vec2f(-flow.y,flow.x);
    let a = textureSample(waterTexture, waterSampler, p + phase * (vec2f(6., -12.) - round(flow))) - .5;
    let drift = vec2f(-p.y, p.x);
    let b = textureSample(waterTexture, waterSampler, p * 1.83 + drift * .85 +
                          phase * (vec2f(-14., 16.) - round(flow * 1.83 + crossFlow * .85))) - .5;
    let c = textureSample(waterTexture, waterSampler, p * 4.92 - drift * 2.15 +
                          phase * (vec2f(32., -27.) - round(flow * 4.92 - crossFlow * 2.15))) - .5;
    // A broad mip-filtered height field, shared by R, G and B. It travels
    // with the waves in world space, with no screen grain or frame seed.
    let broad = textureSample(waterTexture, waterSampler,
                    p * .32 + phase * (vec2f(-2.,-3.) - round(flow * .32))).z - .5;
    let tone = .115 * broad + .035 * a.z + .017 * b.z;

    if (profile == WATER_UNDERWATER) {
        // Through the side of the pool. Keep the original silhouettes
        // and the refracted waterline, with blue light falling off below it.
        let depth = clamp(-world.y / 620., 0., 1.);
        let top = 1. - smoothstep(.0,.34,depth + .034 * b.z);
        let beams = textureSample(waterTexture, waterSampler,
            vec2f(p.x * 2.5 + depth * .066, depth * .025) + phase * vec2f(8., 3.)).z;
        let rays = smoothstep(.50, .73, beams) * (1. - depth);
        let shaft = vec3f(.36,.59,.56) * (rays * .38 + top * .58);
        let caustic = smoothstep(.12,.45, a.w + b.w + c.w * .38);
        let detail = vec3f(.13,.39,.42) * (caustic * top * .30);
        let transmission = vec3f(.84 - depth * .15, .95 - depth * .18, 1. - depth * .16);
        let water = original * transmission + (shaft + detail + vec3f(.014,.024,.026)) * (1. - original)
                  + vec3f(tone * (.45 + .48 * top));
        return clamp(mix(original, water, params.x * (1. - .40 * params.w)), vec3f(0.), vec3f(1.));
    }
    let coarse = a.xy * .23 + b.xy * .154;
    let slope = (coarse + c.xy * .09) * select(1., .48, profile == WATER_BAY);
    let N = normalize(vec3f(slope.x, 1., slope.y));
    let R = reflect(-V, N);
    let grazing = 1. - clamp(dot(N, V), .0, 1.);
    let square = grazing * grazing;
    let fresnel = square * square * grazing;
    let lum = dot(original, vec3f(.25, .6, .15));
    // The projected lagoons in m674 and m676 are always lit by day.
    // Specialize just their lighting. Keep the same wave scale arithmetic
    // on all drivers so the filtered highlights land on the same texels.
    let night = select(params.w, 0., profile == WATER_BARRELS || profile == WATER_PIER);
    let sky = smoothstep(.08, .74, R.y);
    let lightness = clamp(3.0 * lum, .1, 1.);
    let height = a.z * .7 + b.z * .32;
    let variation = .34 * height + slope.y * 2.18 + c.z * .16;
    let crest = a.y * -.57 + b.y * -.50 + c.y * -.27 + c.a * .23 + a.z * .32;
    // A sunlit patch is a crest facing the light. Break it into short,
    // solid flecks with the crosswind slope, then filter the edges in
    // screen space so the glitter fades smoothly out to the horizon.
    let glint = crest + .32 * c.x - .41 * abs(b.x + .4 * c.y);
    let band = clamp(.6 * fwidth(glint), .015, .13);
    let broken = smoothstep(.247 - band, .247 + band, glint)
               * min(1., .059 / band) * smoothstep(-.28, .08, c.w - b.z);
    let sheen = smoothstep(.04,.29,crest);
    let refDay = mix(vec3f(.83,.91,.91), vec3f(.35,.63,.77), sky);
    var reflection = mix(refDay, vec3f(.32,.43,.64) * (1.1 - .66 * sky), night);
    var body = vec3f(0.);
    var sparkle = vec3f(.62,.60,.56) * broken * mix(.98,.34,night);
    var shade = mix(vec3f(.12,.20,.21), vec3f(.066,.10,.17), night);
    if (profile == WATER_FALLS) {
        // Sky in the middle of the river, reflected leaves at the edges.
        // Preserve the bed and the changing shadows of the floating wood.
        let canopy = smoothstep(70.,650.,abs(world.x) + broad * 116. + slope.x * 295.);
        let sun = smoothstep(.16,.82,lum);
        let deep = mix(vec3f(.105,.365,.364),vec3f(.31,.755,.708),sun);
        let moon = mix(vec3f(.049,.122,.191),vec3f(.22,.43,.472),sun);
        let trees = mix(vec3f(.31,.53,.301),vec3f(.10,.209,.239),night);
        reflection = mix(reflection, trees, .31 + .64 * canopy);
        let transmitted = mix(original, vec3f(lum), .44);
        body = mix(mix(deep, moon, night), transmitted, .34);
        body = mix(body, trees * (.63 + .55 * sun), .27 * canopy);
        body += vec3f(.076,.083,.058) * smoothstep(.14,.48,a.w + b.w + .3*c.w) * sun;
        shade = mix(vec3f(.164,.204,.167),vec3f(.097,.139,.147),night);
        sparkle *= .78;
    } else if (profile == WATER_BROOK || profile == WATER_SPRING) {
        // The forest pond and the short run under the wooden bridge.
        // Keep the reflected clouds, the cutout ripples and sandy edge
        // across all layers, in one continuous, horizontal wave field.
        let sand = smoothstep(-.24,.40,original.r - original.b);
        let clouds = smoothstep(.49,.81,original.r + .076 * a.y + .048 * b.x);
        let sunlit = smoothstep(.22,.87,lum);
        let deep = mix(vec3f(.098,.337,.315), vec3f(.37,.707,.565), sunlit);
        let dusk = mix(vec3f(.057,.141,.203), vec3f(.183,.427,.486), sunlit);
        let bottom = mix(vec3f(.59,.771,.522), vec3f(.121,.217,.236), night);
        let pool = mix(mix(deep, dusk, night), bottom, sand);
        body = mix(original, pool, .65 + .18 * sand);
        let sun = (1. - night) * (1. - sand);
        body = mix(body, vec3f(.89,.98,.96), clouds * sun * .47);
        let caustic = smoothstep(.19,.39,a.w + b.w + c.w * .45);
        body += vec3f(.11,.154,.107) * caustic * (.17 + sun);
        reflection = mix(reflection, vec3f(.29,.51,.36), sand * (1. - night));
        // Small cool highlights survive in the shadow of the tree at night.
        sparkle *= .61 - .35 * sand;
        body += vec3f(.153,.292,.395) * night * (.143 * sheen + broken) * (1. - .49 * sand);
        shade *= .68;
    } else if (waterShallow) {
        // Keep the underwater colours and the shadows of the original scene.
        let sunlit = smoothstep(.16,.75,lum);
        let clear = mix(vec3f(.098,.424,.497), vec3f(.354,.873,.843), sunlit);
        let nightWater = mix(vec3f(.059,.099,.212), vec3f(.167,.403,.544), sunlit);
        let water = mix(clear, nightWater, night);
        let chroma = original - lum;
        let saturation = max(max(chroma.r,chroma.g),chroma.b);
        let visible = .11 + .41 * smoothstep(.08,.28,saturation);
        body = mix(water, original, .30) + chroma * visible;
        let caustic = smoothstep(.14,.39,a.w + b.w + c.w * .38);
        body += vec3f(.08,.14,.12) * caustic * sunlit;
        if (profile == WATER_HARBOR) {
            // Preserve the diverging colours of fish and the pale treasure
            // beacons under the boats, especially through the night rain.
            let contrast = max(original.r, max(original.g,original.b))
                         - min(original.r, min(original.g,original.b));
            let catchLight = smoothstep(.54,.73,lum);
            let item = smoothstep(.16,.36,contrast) * smoothstep(.16,.39,lum);
            body = mix(body, original, .78 * max(catchLight, item));
            sparkle *= 1. - .83 * catchLight;
        }
        if (profile == WATER_BARRELS || profile == WATER_PIER) {
            // A shallow, sunny lagoon. Transmit the undulating silhouettes
            // of the barrels, planks and fish through the sunlit surface.
            let lagoon = mix(vec3f(.087,.451,.571), vec3f(.359,.899,.878), sunlit);
            body = mix(body, lagoon, .45) + vec3f(.065,.095,.08) * caustic;
            shade = vec3f(.22,.25,.22);
        }
        if (profile == WATER_POND) {
            body = mix(original, vec3f(.337,.63,.432) * (.5 + .6 * lum), .57);
            sparkle *= .61;
        }
    } else if (profile == WATER_BAY) {
        // Shallow shelf around the islands, deeper blue between them.
        let shelf = 1. - smoothstep(.02,1.,shore + height * .09);
        // The sheltered basin is shallow even halfway between the docks.
        let basin = length((world.xz - vec2f(-625.,2480.)) * vec2f(.00029,.00036));
        let sand = (1. - smoothstep(.15,1.17,basin + height * .09)) * .70;
        let clear = smoothstep(.25,.59,lum) * .22 + mix(sand, .81, shelf);
        let daylight = mix(vec3f(.057,.311,.607), vec3f(.569,.926,.859), clear);
        let moonlight = mix(vec3f(.038,.096,.23), vec3f(.155,.448,.551), clear);
        body = mix(mix(daylight, moonlight, night), original, .17);
        let sun = smoothstep(.14,.37,a.w + b.w + c.w * .52);
        body += vec3f(.11,.12,.08) * (sun * shelf * (1. - .52 * night));
        shade = mix(vec3f(.16,.22,.235), vec3f(.12,.20,.34), night);
        sparkle *= .47;
    } else if (profile == WATER_STREAM || profile == WATER_CASCADE) {
        let jade = mix(vec3f(.151,.312,.268),vec3f(.558,.768,.619),smoothstep(.13,.82,lum));
        body = mix(jade, mix(original, vec3f(lum),.29), .454);
        reflection = mix(vec3f(.925,.803,.628),vec3f(.527,.686,.606),sky);
        shade = vec3f(.176,.18,.136);
    } else if (profile == WATER_MENU) {
        // Keep the split day/night lighting on the mode-select island.
        let bright = smoothstep(.15, .77, lum);
        let tint = mix(vec3f(.079,.169,.362), vec3f(.36,.765,.766), bright);
        body = mix(original, tint, .47);
        sparkle *= .2 + .8 * bright;
    } else if (profile == WATER_RAPIDS) {
        let skyLight = smoothstep(.13,.85,lum);
        body = mix(vec3f(.131,.315,.353),vec3f(.387,.727,.652),skyLight);
        body = mix(body, mix(original, vec3f(lum), .3), .36 + .35 * night);
        reflection = mix(reflection,vec3f(.414,.513,.306),.39 * (1. - night));
    } else if (profile == WATER_CAVE) {
        // A dimmer, cooler reflection inside the cave.
        body = mix(original, vec3f(lum), .33) * vec3f(1.08,.97,.99);
        reflection = mix(vec3f(.416,.373,.568), vec3f(.101,.09,.164), sky);
        sparkle = vec3f(.33,.29,.41) * broken;
        shade = vec3f(.10,.21,.30);
    } else {
        let open = mix(vec3f(.112,.291,.41),vec3f(.333,.702,.714), smoothstep(.18,.79,lum));
        body = mix(open, mix(original, vec3f(lum), .17), .54 + .36 * night);
    }
    // Both the apparent bottom and the low-angle reflection pick up the
    // nearest material. Keep the ripple line narrow inside this wider shelf.
    let reach = select(select(2.34, 1.06, profile == WATER_BEACH), .43, profile == WATER_BAY);
    if (shore < reach) {
        let depth = shore + (.14 * broad + .25 * height) * shore * (1. - shore / reach);
        let shallows = 1. - smoothstep(.0,reach,depth);
        let wall = bank.yzw * mix(vec3f(1.,1.,.99),vec3f(.46,.53,.65),night);
        let facing = mix(wall, reflection, .19);
        let shallowsTint = mix(facing, vec3f(dot(facing,vec3f(.25,.6,.15))),.13);
        body = mix(body, shallowsTint, .52 * shallows);
        reflection = mix(reflection, facing, .94 * shallows);
    }
    let reflected = mix(body, reflection, .08 + .72 * fresnel);
    let ripples = shade * (variation + .46 * sheen);
    var color = reflected + lightness * (ripples + sparkle + vec3f(tone * (1. - .43 * night)));
    let edgeNoise = .84 * a.z + .68 * b.x + .78 * c.y;
    let foam = (a.w + b.w + c.w * .75) + height * .48;
    if (profile == WATER_FALLS || profile == WATER_CASCADE || profile == WATER_STREAM) {
        // At the lip, spray starts as broken patches. Below the bend the
        // same patches stretch into long, aerated, downward-moving ribbons.
        var across = plane.x;
        var down = plane.y;
        var amount = 1.;
        var impact = 0.;
        if (profile == WATER_FALLS) {
            amount = smoothstep(88., 370., down + 77. * edgeNoise);
        } else if (profile == WATER_CASCADE) {
            impact = 1. - smoothstep(0., 173., world.y - water_contact(0u).w);
        } else if (profile == WATER_STREAM) {
            let h = -1198. - world.y;
            let radial = world.xz - vec2f(1010.,-2320.);
            across = dot(radial,vec2f(.87,-.49));
            down = water_fall_travel(h);
            let apron = min(distance(world.xz,vec2f(-929.,-4490.)),distance(world.xz,vec2f(157.,-5650.)));
            impact = (1. - smoothstep(138.,485.,apron + 92. * edgeNoise)) * smoothstep(351.,431.,h);
            amount = smoothstep(0.,61.,h) * (1. - smoothstep(394.,432.,h));
        }
        let sheet = textureSample(waterTexture, waterSampler,
                    vec2f(across * .00147, down * .000196) - phase * vec2f(1.,88.)) - .5;
        let froth = smoothstep(-.24,.29,.79 * sheet.w + .91 * sheet.z + .18 * a.y + .24 * foam);
        let streak = smoothstep(-.32,.27, sheet.x + .58 * sheet.z + .2 * b.w);
        let white = mix(vec3f(.994,.995,.967), vec3f(.749,.834,.903),night);
        let glass = mix(color,white,.41 + .37 * streak);
        let curtain = mix(glass,white,.26 + .72 * froth + .25 * impact * (1. - froth));
        color = mix(color,curtain,clamp(amount + impact * (.61 + .39 * froth),0.,1.));
    }
    if (profile == WATER_SPRING) {
        // The jet lands off-centre in the fountain. Waves expand out from
        // the contact ring. Only the agitated water near the jet turns white.
        let r = distance(world.xz,vec2f(-1804.,-3636.)) + 26. * edgeNoise;
        let ripple = cos(r * .054 - phase * (6.28318531 * 1376.));
        let ring = smoothstep(.63,.99,ripple) * (1. - smoothstep(110.,380.,r));
        let spray = (1. - smoothstep(54.,163.,r)) * (.62 + .38 * smoothstep(-.33,.28,foam));
        let white = mix(vec3f(.996,.997,.965),vec3f(.703,.815,.876),night);
        color = mix(color,white,max(spray, ring * .27));
    }
    if (profile != WATER_BAY && shore < 1.) {
        let shade = select(night, 1. - smoothstep(.16,.51,lum), profile == WATER_MENU);
        color = water_line(color, shore, edgeNoise, foam, 1. / 3.25, shade);
    }
    if (profile == WATER_MOON) {
        // Reflect the moon on the channel, at its position in the night
        // backdrop. Slope offsets stretch the glints towards the viewer.
        let moon = vec3f(-5.,-703.,10744.);
        let hit = world.xz - V.xz * ((moon.y - world.y) / max(.06,V.y));
        let sep = (hit - moon.xz) * vec2f(.0018,.00035) + slope * vec2f(15.,33.);
        let light = 1. / (1. + dot(sep,sep));
        color += vec3f(.46,.65,.71) * light * (.28 + 1.16 * sheen);
        color += vec3f(.59,.55,.42) * light * light * smoothstep(.08,.39,foam);
    } else if (profile == WATER_BAY) {
        color = water_line(color, shore, edgeNoise, foam, .095, night);
        let mirror = slope * 1140. - V.xz * (202. / max(.32,V.y));
        color = water_ships(color, world.xz, dt, mirror, edgeNoise, foam, night);
    } else if (profile == WATER_BROOK) {
        let pad = water_contact(0u);
        if (pad.z > .5) {
            let velocity = water_contact(1u).xy;
            let d = surface.xz - (pad.xy + dt * velocity);
            let r = length(d);
            if (r < 740.) {
                // Reflected leaf under the pad and bow wave on its leading
                // edge. Break the wake where it joins the model's own rings.
                let mirror = d + slope * 626. + V.xz * (71. / max(.33,V.y));
                let leaf = 1. - smoothstep(143.,331.,length(mirror));
                color = mix(color, vec3f(.043,.256,.163), .67 * leaf);
                color = water_line(color, r - 265., edgeNoise, foam, 64., night);
                let forward = dot(velocity,d) / max(1.,12. * r);
                let ridge = abs(r - 295. + edgeNoise * 108. + height * 73.);
                let bow = (1. - smoothstep(1.,36.,ridge)) * smoothstep(-.75,.63,forward + foam);
                let back = abs(length(d + velocity * 11.) - 357. + edgeNoise * 81.);
                let wake = (1. - smoothstep(0.,25.,back)) * smoothstep(-.14,.33,foam);
                color = mix(color, vec3f(.865,.998,.998), min(.78,.69 * bow + .48 * wake));
            }
        }
    } else if (profile == WATER_MENU) {
        let q = world.xz - vec2f(-1150.,134.);
        let hull = length(vec2f(q.x, max(abs(q.y) - 102., 0.))) - 146.;
        color = water_line(color, hull, edgeNoise, foam, 39., 0.);
    } else if (profile == WATER_HARBOR) {
        let distort = slope * 490. - V.xz * (113. / max(.4,V.y));
        let contact = water_harbor(world.xz, dt, distort);
        // The widest wake fades out inside the tested 185-unit margin.
        if (contact.x > 185. && contact.y == 0.) {
            return clamp(mix(original, color, params.x), vec3f(0.), vec3f(1.));
        }
        color = mix(color, vec3f(.17,.19,.32), contact.y * .42);
        let wake = (1. - smoothstep(.0,1.,abs(contact.x / 96. + edgeNoise))) * contact.z;
        color += vec3f(.46,.74,.85) * wake * (.40 + smoothstep(.03,.32,foam)) * (1. - .57 * night);
        color = water_line(color, contact.x, edgeNoise, foam, 28. + 16. * contact.z, night);
    } else if (profile == WATER_FALLS) {
        let edge = water_platforms(world, dt);
        let timber = vec3f(.589,.359,.177) * (1. - .51 * night);
        let near = 1. - smoothstep(0.,96.,edge + edgeNoise * 14.);
        color = mix(color,timber,.16 * near * (1. - smoothstep(155.,292.,world.z)));
        color = water_line(color, edge, edgeNoise, foam, 21., night);
    } else if (profile == WATER_BARRELS) {
        // The furthest rim is the half-diagonal of the timber plus
        // 3.25 foam widths. Keep that test out of the middle of the lagoon.
        let delta = world.xz - vec2f(-1013.,-916.);
        if (all(abs(delta) < vec2f(520.))) {
            let side = water_log_raft(world.xz, vec2f(-1013.,-916.), vec2f(-.5,.8660254));
            color = water_line(color, side, edgeNoise, foam, 34., night);
        }
        if (!all(abs(world.xz) < vec2f(665.))) {
            return clamp(mix(original, color, params.x), vec3f(0.), vec3f(1.));
        }
        let rim = water_barrels(world.xz);
        // Leave room for a broken secondary ripple around each barrel.
        // The submerged silhouette comes from the original scene copy.
        color = water_line(color, rim + 2., edgeNoise, foam, 15., night);
    } else if (profile == WATER_PIER) {
        // Pier Factor. Eight floating lane markers and the stone quay.
        let buoy = clamp(round(world.z * .002), 3., 10.) * 500.;
        let side = water_log_raft(world.xz, vec2f(-1400.,800.), vec2f(-.34202,.93969));
        let edge = min(side, distance(world.xz, vec2f(-1300., buoy)) - 48.);
        if (edge < 102. && world.z > 100. && world.z < 7900.) {
            color = water_line(color, edge, edgeNoise, foam, 24., night);
        }
    } else if (profile == WATER_CAVE || profile == WATER_RAPIDS) {
        if (profile == WATER_CAVE) {
            let local = world.xz - water_contact(1u).xy;
            color += water_lanterns(local, eye.xyz - world, slope, sheen);
            let post = length(water_lantern_offset(local)) - 40.;
            color = water_line(color, post, edgeNoise, foam, 38., night);
        }
        color = water_line(color, water_raft(world.xz, dt), edgeNoise, foam, 48., night);
    }
    return clamp(mix(original, color, params.x), vec3f(0.), vec3f(1.));
}

// A short wake across the wet floor. Only the riders in this camera can
// displace this water. Ignore a rider in the air or on a different slope.
fn water_wake(world: vec3f, pose: vec4f, height: f32, dt: f32, radius: f32, noise: f32) -> f32 {
    let d = pose.xy + dt * pose.zw - world.xz;
    if (abs(d.x) > radius * 4.8 || abs(d.y) > radius * 3.) { return 0.; }
    let speed = length(pose.zw);
    let dir = pose.zw / max(1.,speed);
    let q = vec2f(dot(d,dir), abs(dot(d, vec2f(-dir.y,dir.x)))) / radius;
    let edge = length(vec2f(min(q.x,0.),q.y)) - 1. - max(0.,q.x) * .32 + noise * .42;
    let rim = 1. - smoothstep(.022,.43,abs(edge));
    let tail = (1. - smoothstep(.13,4.8,q.x)) * smoothstep(5.,34.,speed);
    let touching = 1. - smoothstep(85.,210.,abs(height - world.y));
    return rim * tail * touching;
}

// Cash Flow is a thin film over a coloured floor, plus separate moving
// translucent spray. Elongate the ripples along the downhill (+X) axis.
// A single period moves every sample an integer number of tiles.
fn water_flume(base: vec4f, world: vec3f, eye: vec4f, params: vec4f, across: f32) -> vec4f {
    let lane = (across - .5) * 6.4;
    let side = select(lane * 631., world.z, waterProfile == WATER_SLIDE);
    let uv = vec2f(side, world.x) * vec2f(.00074,.000295);
    let t = eye.w / 1024.;
    let a = textureSample(waterTexture, waterSampler, uv + t * vec2f(14.,-470.)) - .5;
    let chop = uv * vec2f(1.96,2.75) + uv.yx * vec2f(.327,-.235);
    let b = textureSample(waterTexture, waterSampler, chop + t * vec2f(-232.,-1902.) + a.xy * .046) - .5;
    if (waterProfile == WATER_SLIDE) {
        // Keep the game's alpha texture and vertex falloff as a ceiling.
        // Gaps in the breaking crests expose the clear racing surface.
        let foam = smoothstep(-.055,.31, a.z + b.w + b.z * .68);
        let coverage = (.12 + .78 * foam) * (.48 + .52 * smoothstep(.15,.85,base.a));
        return vec4f(base.rgb, base.a * mix(1., coverage, params.x));
    }
    let V = normalize(eye.xyz - world);
    let slope = a.xy + b.xy * .61;
    let grazing = 1. - clamp(V.y + dot(slope, V.zx) * .25, 0., 1.);
    let fresnel = grazing * grazing * grazing;
    let glint = -.68 * slope.y + a.z * .24 + b.w * .58 - .42 * abs(slope.x);
    let band = clamp(.58 * fwidth(glint), .027, .12);
    let sun = smoothstep(.305 - band,.305 + band,glint) * min(1., .05 / band);
    let sky = smoothstep(.015,.29,glint);
    // The centre 5/16 of the atlas is the running surface. The end
    // cap repeats that UV range on near-vertical triangles.
    let n = cross(dpdx(world),dpdy(world));
    if (abs(lane) >= 1. || n.y * n.y < .8 * dot(n,n)) { return base; }
    let dt = select(0.,(eye.w - params.z) * 60.,params.z >= 0.);
    let h = water_contact(3u);
    let noise = a.x + b.w * .75;
    var wake = .0;
    if (h.w > 0.) {
        wake = water_wake(world,water_contact(0u),h.x,dt,params.y,noise);
    }
    if (h.w > 1.) {
        wake = max(wake,water_wake(world,water_contact(1u),h.y,dt,params.y,noise));
    }
    if (h.w > 2.) {
        wake = max(wake,water_wake(world,water_contact(2u),h.z,dt,params.y,noise));
    }
    let sparkle = mix(vec3f(1.,1.,.99),vec3f(.75,.87,1.),params.w);
    let bright = .089 * a.w + .047 * b.w + .067 * slope.x + .041 * a.z;
    let bank = smoothstep(.74,1.,abs(lane) + noise * .11);
    let edge = 1. - abs(lane);
    let lip = 1. - smoothstep(.009,.092,abs(edge - .044 + noise * .051));
    let lace = smoothstep(-.07,.22, b.w - a.y * .68);
    let light = (.20 * fresnel + .23 * sky + .51 * sun + (.26 * bank + .56 * lip + 1.12 * wake) * (.48 + lace))
              * (1. - .51 * params.w);
    let shade = .28 * bank + .045 * smoothstep(-.07,.39,-glint);
    let transmission = base.rgb * (1. + bright - shade);
    let surface = mix(transmission, sparkle, min(.95, light));
    return vec4f(clamp(mix(base.rgb, surface, params.x), vec3f(0.), vec3f(1.)), base.a);
}

fn water_fragment(base: vec4f, world: vec3f, eye: vec4f, params: vec4f, detail: vec4f) -> vec4f {
    if (waterProfile == WATER_SPOUT) {
        // The two sides of the fountain jet add their light to the scene.
        // Keep the intensity mask in each layer or the overlap clips white.
        let across = dot(world.xz, vec2f(.83,-.56));
        let fall = water_fall_travel(-790. - world.y);
        let p = vec2f(across * .00177, fall * .00029);
        let phase = eye.w / 1024.;
        let a = textureSample(waterTexture, waterSampler, p - phase * vec2f(1.,135.)) - .5;
        let b = textureSample(waterTexture, waterSampler, p * 2.36 - phase * vec2f(-4.,319.)) - .5;
        let bubbles = smoothstep(-.23,.28, a.z + .8 * b.z + .52 * a.x);
        let spray = 1. - smoothstep(0.,148.,world.y + 1528.);
        let mask = dot(base.rgb,vec3f(.25,.60,.15)) * (.41 + .69 * bubbles + .17 * spray);
        let tint = mix(vec3f(1.,.998,.959),vec3f(.80,.86,.935),params.w);
        return vec4f(mix(base.rgb, tint * mask, params.x), base.a);
    }
    if (waterProfile == WATER_RIVER_FOAM) {
        // The original translucent overlays include a solid white ribbon
        // along both banks. Break it up with the current underneath it.
        let scale = .00045 * params.y;
        let p = water_rapids_path(world.xz) * scale;
        let flow = round(rapidsSpeed * scale * 1024.);
        let wave = textureSample(waterTexture, waterSampler,
                                 p + (eye.w / 1024.) * vec2f(6., -12. - flow)) - .5;
        let bubbles = smoothstep(-.25,.28, wave.z + .75 * wave.w);
        let open = smoothstep(.36,1.89,detail.x);
        let opacity = mix(.025 + .23 * bubbles, .32 + .46 * bubbles, open);
        return vec4f(base.rgb, base.a * mix(1., opacity, params.x));
    }
    if (waterProfile == WATER_FLUME || waterProfile == WATER_SLIDE) {
        return water_flume(base, world, eye, params, detail.x);
    }
    return vec4f(water_surface(base.rgb, world, eye, params, detail), base.a);
}
)wgsl";
} // namespace aurora::gx
