"""Intersect captured Party Mode triangles with the original directional lights.

Supply posed view-space triangles and GX camera parameters from the same game tick.
The dimensions describe the physical target, including any viewport offset.
"""

import argparse
from dataclasses import dataclass
from pathlib import Path

import numpy as np


STAFF = 1
BODY = 2


@dataclass
class Geometry:
    triangles: np.ndarray
    flags: np.ndarray
    names: np.ndarray
    materials: np.ndarray


@dataclass
class Light:
    kind: int
    position: np.ndarray
    direction: np.ndarray
    weight: float


@dataclass
class Camera:
    tick: int
    camera_id: int
    projection: tuple[float, ...]
    viewport: tuple[float, ...]
    rect: tuple[int, ...]
    size: tuple[int, ...]
    sample_delta: tuple[float, ...]
    ray_bias: float


def read_capture(path):
    with path.open(encoding="utf-8") as stream:
        triangles = []
        flags = []
        names = []
        materials = []
        lights = []
        tick = None
        camera = None
        for line in stream:
            words = line.split()
            if not words or words[0].startswith("#"):
                continue
            tag, *args = words
            if tag == "TICK":
                tick = int(args[0])
                camera = int(args[-1])
            elif tag == "MESH":
                flag, name, count, *material = args
                for _ in range(int(count)):
                    triangle = np.asarray(stream.readline().split(), dtype=float).reshape(3, 3)
                    triangles.append(triangle)
                    names.append(name)
                    flags.append(int(flag))
                    materials.append(int(material[0]) if material else -1)
            elif tag == "LIGHT":
                kind, *values = args
                vector = np.asarray(values, dtype=float)
                lights.append(Light(int(kind), vector[:3], vector[3:6], vector[6]))
            else:
                raise ValueError(f"Unexpected capture record {tag}")
    return tick, camera, Geometry(np.asarray(triangles), np.asarray(flags),
                                  np.asarray(names), np.asarray(materials)), lights


def read_camera(path):
    records = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.strip():
            tag, *values = line.split()
            records[tag] = values
    target = tuple(map(int, records["TARGET"]))
    viewport_px = np.asarray(records["VIEWPORT"][:4], dtype=float)
    viewport = viewport_px / np.tile(target, 2)
    rect = tuple(map(int, records["RECT"]))
    rect = (rect[0], rect[1], rect[0] + rect[2], rect[1] + rect[3])
    jitter = np.asarray(records["JITTER"], dtype=float)
    sample_offset = np.asarray(records["SAMPLE_OFFSET"], dtype=float)
    return Camera(
        int(records["TICK"][0]), int(records["TICK"][-1]),
        tuple(map(float, records["PROJECTION"])), tuple(viewport),
        rect, target, tuple(sample_offset - jitter), float(records["RAY_BIAS"][0]),
    )


class TriangleTests:
    """Two-sided Möller–Trumbore intersections without shared renderer code."""

    def __init__(self, triangles):
        if not len(triangles):
            raise ValueError("No triangles in the requested intersection set")
        self.vertex = triangles[:, 0]
        self.edge_a = triangles[:, 1] - self.vertex
        self.edge_b = triangles[:, 2] - self.vertex
        normal = np.cross(self.edge_a, self.edge_b)
        norm = np.linalg.norm(normal, axis=1, keepdims=True)
        self.normal = normal / np.maximum(norm, 1e-20)
        self.batch_size = max(1, min(512, 500_000 // len(triangles)))

    def nearest(self, origin, direction, distance=np.inf, bias=0.0, exclude=None):
        p_vec = np.cross(direction[:, None, :], self.edge_b)
        det = np.einsum("ijk,jk->ij", p_vec, self.edge_a)
        reciprocal = np.divide(1, det, out=np.zeros_like(det), where=np.abs(det) > 1e-10)
        t_vec = origin[:, None, :] - self.vertex
        u = np.einsum("ijk,ijk->ij", t_vec, p_vec) * reciprocal
        q_vec = np.cross(t_vec, self.edge_a)
        v = np.einsum("ik,ijk->ij", direction, q_vec) * reciprocal
        t = np.einsum("jk,ijk->ij", self.edge_b, q_vec) * reciprocal
        good = (u >= 0) & (v >= 0) & (u + v <= 1) & (t > bias) & (t < distance)
        if exclude is not None:
            good &= np.arange(self.vertex.shape[0]) != exclude[:, None]
        hit = np.where(good, t, np.inf)
        pick = hit.argmin(axis=1)
        return pick, hit[np.arange(len(pick)), pick]


def perspective_points(receiver_triangles, width, height, tan_half_fov, aspect, viewport,
                       roi, sample_delta):
    view_x, view_y, view_w, view_h = np.asarray(viewport) * [width, height, width, height]
    if np.any(receiver_triangles[:, :, 2] >= 0):
        raise ValueError("Receiver bounding box crosses the camera plane")
    projected = receiver_triangles[:, :, :2] / -receiver_triangles[:, :, 2, None]
    projected = (projected / [tan_half_fov * aspect, -tan_half_fov] + 1) / 2
    projected = projected * [view_w, view_h] + [view_x, view_y] - sample_delta
    low = np.maximum(np.floor(projected.min(axis=(0, 1))).astype(int), 0)
    high = np.minimum(np.ceil(projected.max(axis=(0, 1))).astype(int), [width, height])
    if roi:
        low = np.maximum(low, roi[:2])
        high = np.minimum(high, roi[2:])
    x, y = np.meshgrid(np.arange(low[0], high[0]), np.arange(low[1], high[1]))
    sample_pixels = np.stack((x.flatten(), y.flatten()), axis=1)
    ndc = (sample_pixels + 0.5 + sample_delta - [view_x, view_y]) / [view_w, view_h] * 2 - 1
    ray = np.stack((ndc[:, 0] * tan_half_fov * aspect,
                    -ndc[:, 1] * tan_half_fov, -np.ones(len(ndc))), axis=1)
    return sample_pixels, ray


def world_samples(geometry, width, height, tan_half_fov, aspect, viewport, receiver, materials,
                  roi=None, sample_delta=(0.0, 0.0), clip_range=(0.0, np.inf)):
    receiver_mask = ((geometry.flags & BODY) != 0) & (geometry.names == receiver)
    if materials:
        receiver_mask &= np.isin(geometry.materials, materials)
    if not np.any(receiver_mask):
        raise ValueError(f"No matching mesh {receiver} with requested materials {materials}")
    pixels, rays = perspective_points(geometry.triangles[receiver_mask], width, height,
                                      tan_half_fov, aspect, viewport, roi, sample_delta)
    tests = TriangleTests(geometry.triangles)
    results = []
    for i in range(0, len(rays), tests.batch_size):
        part = slice(i, i + tests.batch_size)
        ray = rays[part]
        # Eye rays use z=-1, so their distance parameter is forward view depth.
        visible_id, visible_distance = tests.nearest(
            np.zeros_like(ray), ray, distance=clip_range[1], bias=clip_range[0]
        )
        selected = np.isfinite(visible_distance) & receiver_mask[visible_id]
        if np.any(selected):
            face = visible_id[selected]
            points = ray[selected] * visible_distance[selected, None]
            normal = tests.normal[face].copy()
            # Orient geometric normals toward the camera for this independent visibility check.
            flips = np.sum(normal * points, axis=1) > 0
            normal[flips] *= -1
            results.append((pixels[part][selected], face, points, normal))
    if not results:
        raise ValueError(f"No visible pixels from mesh {receiver}")
    return tuple(np.concatenate(value) for value in zip(*results))


def cast_light(tests, light, points, normals, receiver, directional_kind, bias, max_distance):
    if light.kind == directional_kind:
        directions = np.broadcast_to(-light.direction, points.shape).copy()
        limit = max_distance
    else:
        directions = light.position - points
        limit = np.minimum(max_distance, np.linalg.norm(directions, axis=1, keepdims=True) - bias)
    directions /= np.linalg.norm(directions, axis=1, keepdims=True)
    cosine = np.sum(normals * directions, axis=1)
    near_triangles = []
    distances = []
    for i in range(0, len(points), tests.batch_size):
        part = slice(i, i + tests.batch_size)
        origin = points[part]
        distance = limit[part] if isinstance(limit, np.ndarray) else limit
        near_triangle, hit = tests.nearest(origin, directions[part], distance=distance,
                                           bias=bias, exclude=receiver[part])
        near_triangles.append(near_triangle)
        distances.append(hit)
    return np.concatenate(near_triangles), np.concatenate(distances), cosine


def representative_indices(pixels, mask, width, height, count):
    """Prefer interior pixels whose immediate neighbors have the same geometric result."""
    mask_image = np.zeros((height + 2, width + 2), dtype=bool)
    mask_image[pixels[mask, 1] + 1, pixels[mask, 0] + 1] = True
    indices = np.flatnonzero(mask)
    if not len(indices):
        return indices
    cols, rows = pixels[indices].T + 1
    neighborhood = sum(mask_image[rows + dr, cols + dc].astype(int)
                       for dr in (-1, 0, 1) for dc in (-1, 0, 1))
    chosen = indices[neighborhood == neighborhood.max()]
    return chosen[np.linspace(0, len(chosen) - 1, min(count, len(chosen)), dtype=int)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--camera-file", type=Path, help="Defaults to <capture>.camera when it exists")
    parser.add_argument("--size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    parser.add_argument("--projection", type=float, nargs=2, metavar=("TAN_HALF_FOV", "ASPECT"))
    parser.add_argument("--viewport", type=float, nargs=4)
    parser.add_argument("--roi", type=int, nargs=4, metavar=("X0", "Y0", "X1", "Y1"),
                        help="Limit reported receiver pixels to an unobstructed screen region")
    parser.add_argument("--bias", type=float)
    parser.add_argument("--distance", type=float)
    parser.add_argument("--receiver", default="body")
    parser.add_argument("--materials", type=int, nargs="+", default=(1, 2, 3),
                        help="For mdparty #86, materials 1, 2 and 3 use the robe texture")
    parser.add_argument("--directional-kind", type=int, default=1)
    parser.add_argument("--include-scene", action="store_true",
                        help="Also intersect third-party casters and eye-ray blockers")
    parser.add_argument("--save", type=Path, help="Save all receiver pixels with per-light hit data as npz")
    args = parser.parse_args()

    tick, camera_id, geometry, lights = read_capture(args.capture)
    camera = None
    auto_camera = Path(str(args.capture) + ".camera")
    if args.camera_file or auto_camera.is_file():
        camera = read_camera(args.camera_file or auto_camera)
        if (tick, camera_id) != (camera.tick, camera.camera_id):
            parser.error("Geometry and camera files describe different ticks or cameras")
        if args.size and tuple(args.size) != camera.size:
            parser.error("Manual dimensions differ from the captured target")
        if args.projection and not np.allclose(args.projection, camera.projection[:2], rtol=1e-6, atol=0):
            parser.error("Manual projection differs from the captured camera")
        if args.viewport and not np.allclose(args.viewport, camera.viewport, rtol=1e-6, atol=0):
            parser.error("Manual viewport differs from the captured camera")
    if camera is None and (not args.size or not args.projection):
        parser.error("Without a camera sidecar supply --size and --projection")

    width, height = args.size or camera.size
    projection = args.projection or camera.projection[:2]
    viewport = args.viewport or (camera.viewport if camera else (0, 0, 1, 1))
    sample_delta = camera.sample_delta if camera else (0, 0)
    clip_range = camera.projection[2:] if camera else (0.0, np.inf)
    bias = args.bias if args.bias is not None else (camera.ray_bias if camera else 0.55)
    distance_limit = args.distance if args.distance is not None else (camera.projection[3] * 2 if camera else 20_000)
    roi = args.roi
    if camera:
        if roi:
            roi = (max(roi[0], camera.rect[0]), max(roi[1], camera.rect[1]),
                   min(roi[2], camera.rect[2]), min(roi[3], camera.rect[3]))
        else:
            roi = camera.rect

    if not args.include_scene:
        tagged = (geometry.flags & (STAFF | BODY)) != 0
        geometry = Geometry(geometry.triangles[tagged], geometry.flags[tagged],
                            geometry.names[tagged], geometry.materials[tagged])
    pixels, receiver, points, normals = world_samples(
        geometry, width, height, *projection, viewport, args.receiver, args.materials,
        roi, sample_delta, clip_range
    )
    staff_only = (geometry.flags & STAFF) != 0
    staff_tests = TriangleTests(geometry.triangles[staff_only])
    staff_names = geometry.names[staff_only]
    other_tests = TriangleTests(geometry.triangles[~staff_only])
    other_names = geometry.names[~staff_only]
    other_receiver = np.cumsum(~staff_only)[receiver] - 1
    recorded = {}
    print(f"tick {tick}, camera {camera_id}, {len(geometry.triangles)} triangles, "
          f"{len(pixels)} visible '{args.receiver}' pixels")
    for i, light in enumerate(lights):
        staff_id, staff_distance, cosine = cast_light(staff_tests, light, points, normals,
                                                     np.full_like(receiver, -1), args.directional_kind,
                                                     bias, distance_limit)
        other_id, other_distance, _ = cast_light(other_tests, light, points, normals, other_receiver,
                                                 args.directional_kind, bias, distance_limit)
        distance = np.minimum(staff_distance, other_distance)
        staff_first = staff_distance < other_distance
        staff_hit = staff_first & (cosine >= 0.2)
        staff_caused = staff_hit & ~np.isfinite(other_distance)
        print(f"light {i}: {light.direction}, weight {light.weight:g}, "
              f"{staff_caused.sum()} front-lit pixels shadowed solely by staff, "
              f"{staff_hit.sum()} with staff first, "
              f"{(np.isfinite(other_distance) & ~staff_first & (cosine >= 0.2)).sum()} with another caster first")
        for index in representative_indices(pixels, staff_caused, width, height, 6):
            print(f"  {tuple(pixels[index].tolist())} shadowed by {staff_names[staff_id[index]]} "
                  f"at distance {staff_distance[index]:.5f} and normal-light cosine {cosine[index]:.5f}")
        first_name = np.where(staff_first, staff_names[staff_id], other_names[other_id])
        recorded[f"first_name_{i}"] = np.where(np.isfinite(distance), first_name, "")
        recorded[f"first_distance_{i}"] = distance
        recorded[f"staff_distance_{i}"] = staff_distance
        recorded[f"other_distance_{i}"] = other_distance
        recorded[f"cosine_{i}"] = cosine
        recorded[f"staff_caused_{i}"] = staff_caused
    if args.save:
        if tick is None or camera_id is None:
            raise ValueError("Capture does not identify its tick and camera")
        np.savez_compressed(args.save, tick=tick, camera=camera_id, size=(width, height),
                            include_scene=args.include_scene, pixels=pixels, positions=points,
                            receiver=receiver, receiver_material=geometry.materials[receiver], **recorded)


if __name__ == "__main__":
    main()
