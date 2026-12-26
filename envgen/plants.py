"""Dry-land plants as real geometry: every rib, spine, twig and leaf is a surface, none is a picture on a card.

The broadleaf and conifer trees a map uses ship with the engine; nothing that ships with it grows in a desert. These
are generated here from the way each plant grows: a saguaro is a pleated column with spines down each crest, a
creosote bush is a vase of grey stems with small resinous leaves at the ends. Shapes and colours are priors taken from
descriptions of the species, not scans of any plant. Units are centimetres, Z up, the root at the origin.

`Mesh.write` stores a mesh for the level build: "EGM1", the vertex and triangle counts, then positions, normals and
UVs as 32-bit floats, colours as four bytes (sRGB-coded albedo, then how leaf-like the point is) and the indices.
"""

from __future__ import annotations

import math
import struct
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

MAGIC = b"EGM1"
UP = np.array([0.0, 0.0, 1.0])
# How leaf-like a surface is: light passes through a leaf, and it stirs in the wind. Wood and cactus do neither.
WOOD, SPINE, LEAF = 0.0, 0.25, 1.0


# A leaf from stalk to tip: how far along, and how broad there beside its broadest.
LEAF_OUTLINE = ((0.0, 0.0), (0.22, 0.78), (0.52, 1.0), (0.82, 0.55), (1.0, 0.0))
LEAF_FACES = np.array([[0, 2, 1], [0, 3, 2], [1, 2, 5], [1, 5, 4], [2, 3, 6], [2, 6, 5], [4, 5, 8], [4, 8, 7], [5, 6, 9], [5, 9, 8],
                       [7, 8, 10], [8, 9, 10]])

LEAF_FACES_MOST = 420_000


def _srgb(linear: np.ndarray) -> np.ndarray:
    linear = np.clip(linear, 0, 1)
    return np.where(linear <= 0.0031308, linear * 12.92, 1.055 * linear ** (1 / 2.4) - 0.055)


def _unit(vector: np.ndarray) -> np.ndarray:
    return vector / np.maximum(np.linalg.norm(vector, axis=-1, keepdims=True), 1e-9)


@dataclass
class Mesh:
    positions: np.ndarray
    normals: np.ndarray
    uvs: np.ndarray
    colours: np.ndarray  # linear albedo, then leafiness
    triangles: np.ndarray

    @property
    def height_cm(self) -> float:
        return float(self.positions[:, 2].max())

    @property
    def radius_cm(self) -> float:
        """How far the plant reaches from its root, leaving out the few points that reach furthest."""
        return float(np.quantile(np.hypot(self.positions[:, 0], self.positions[:, 1]), 0.97))

    def write(self, path: Path) -> None:
        colour = np.concatenate([_srgb(self.colours[:, :3]), np.clip(self.colours[:, 3:4], 0, 1)], axis=1)
        with path.open("wb") as out:
            out.write(MAGIC + struct.pack("<II", len(self.positions), len(self.triangles)))
            for values in (self.positions, self.normals, self.uvs):
                out.write(np.ascontiguousarray(values, "<f4").tobytes())
            out.write(np.round(colour * 255).astype(np.uint8).tobytes())
            out.write(np.ascontiguousarray(self.triangles, "<u4").tobytes())


def read(path: Path) -> Mesh:
    data = path.read_bytes()
    if data[:4] != MAGIC:
        raise ValueError(f"{path} is not a plant mesh")
    vertices, triangles = struct.unpack_from("<II", data, 4)
    offset = 12

    def take(dtype: str, count: int, width: int) -> np.ndarray:
        nonlocal offset
        out = np.frombuffer(data, dtype, count * width, offset).reshape(count, width)
        offset += out.nbytes
        return out

    return Mesh(take("<f4", vertices, 3), take("<f4", vertices, 3), take("<f4", vertices, 2),
                take("u1", vertices, 4) / 255.0, take("<u4", triangles, 3))


@dataclass
class Builder:
    rng: np.random.Generator
    parts: list = field(default_factory=list)
    count: int = 0

    def add(self, positions, normals, colours, triangles, uvs=None) -> None:
        positions = np.asarray(positions, float)
        if uvs is None:
            uvs = np.zeros((len(positions), 2))
        normals, triangles = np.asarray(normals, float), np.asarray(triangles, int)
        # The engine takes a triangle's front from the order of its corners, and lights a two-sided leaf seen from its
        # back with its normal turned round: every triangle has to run the way its own normals point.
        a, b, c = (positions[triangles[:, corner]] for corner in range(3))
        away = np.einsum("ij,ij->i", np.cross(b - a, c - a), normals[triangles].sum(axis=1)) < 0
        triangles = np.where(away[:, None], triangles[:, [0, 2, 1]], triangles)
        self.parts.append((positions, normals, np.asarray(uvs, float), np.asarray(colours, float), triangles + self.count))
        self.count += len(positions)

    def mesh(self) -> Mesh:
        merged = [np.concatenate([part[index] for part in self.parts]) for index in range(5)]
        return Mesh(merged[0], _unit(merged[1]), merged[2], merged[3], merged[4])

    # --- parts -----------------------------------------------------------------------------------------------------

    def tube(self, path: np.ndarray, radii: np.ndarray, sides: int, colour: np.ndarray, leafiness: float = WOOD) -> None:
        """A limb along a path, tapering; `colour` is one for all or one per ring."""
        side, across, _ = frames(path)
        turn = np.linspace(0, 2 * math.pi, sides, endpoint=False)
        ring = np.cos(turn)[None, :, None] * side[:, None] + np.sin(turn)[None, :, None] * across[:, None]
        positions = path[:, None] + ring * np.asarray(radii)[:, None, None]
        shade = np.broadcast_to(np.atleast_2d(colour)[:, None, :], (len(path), sides, 3))
        colours = np.concatenate([shade, np.full((len(path), sides, 1), leafiness)], axis=2)
        self.add(positions.reshape(-1, 3), ring.reshape(-1, 3), colours.reshape(-1, 4), grid(len(path), sides))

    def leaves(self, at: np.ndarray, along: np.ndarray, length: np.ndarray, width: np.ndarray, colour: np.ndarray,
               leafiness: float = LEAF, fold: float = 0.25) -> None:
        """One leaf at each point: folded along its midrib, broadest below the middle, its tip curling away."""
        if not len(at):
            return
        along = _unit(along)
        across = _unit(np.cross(along, _unit(self.rng.normal(size=at.shape))))
        face = np.cross(across, along)
        face = np.where((face[:, 2] < 0)[:, None], -face, face)
        length, width = np.asarray(length)[:, None], np.asarray(width)[:, None]
        curl = self.rng.normal(0.10, 0.12, (len(at), 1))
        corners, normals, uvs = [], [], []
        for t, half in LEAF_OUTLINE:
            spine = at + (along * t - face * curl * t * t) * length
            tilt = face + along * 2 * curl * t
            for side in ((-1, 0, 1) if half else (0,)):
                corners.append(spine + (across * side + face * fold * abs(side)) * width / 2 * half)
                normals.append(tilt - across * side * 0.55 * fold / 0.25)
                uvs.append([side * half * 0.5 + 0.5, t])
        count = len(corners)
        colours = np.concatenate([np.repeat(colour[:, None], count, axis=1), np.full((len(at), count, 1), leafiness)], axis=2)
        colours[:, 0, :3] *= 0.8
        first = np.arange(len(at))[:, None, None] * count
        self.add(np.stack(corners, axis=1).reshape(-1, 3), np.stack(normals, axis=1).reshape(-1, 3), colours.reshape(-1, 4),
                 (first + LEAF_FACES).reshape(-1, 3), np.tile(uvs, (len(at), 1)))

    def feathers(self, at: np.ndarray, along: np.ndarray, length: np.ndarray, pairs: int, leaflet: tuple[float, float],
                 colour: np.ndarray, rise: float = 0.35) -> None:
        """A leaf made of many: pairs of small leaflets down a thin stalk, as on every tree of the pea family."""
        if not len(at):
            return
        rng = self.rng
        along = _unit(along)
        across = _unit(np.cross(along, _unit(rng.normal(size=at.shape))))
        face = np.cross(across, along)
        length = np.asarray(length)[:, None]
        droop = rng.uniform(0.0, 0.35, (len(at), 1))
        places, ways, lengths, tones = [], [], [], []
        for pair in range(pairs):
            t = 0.22 + 0.78 * (pair + 0.5) / pairs
            stem = at + (along * t - UP * droop * t * t) * length
            for side in (-1, 1):
                places.append(stem)
                ways.append(across * side + along * (0.35 + 0.25 * t) + face * rise * rng.uniform(0.2, 1.4, (len(at), 1)))
                lengths.append(leaflet[0] * rng.uniform(0.75, 1.15, len(at)) * (1.1 - 0.35 * abs(2 * t - 1)))
                tones.append(colour * rng.uniform(0.88, 1.12, (len(at), 1)))
        place, way, size, tone = np.concatenate(places), _unit(np.concatenate(ways)), np.concatenate(lengths)[:, None], np.concatenate(tones)
        up = np.tile(face, (2 * pairs, 1))
        wide = _unit(np.cross(way, up)) * leaflet[1] / 2
        normal = _unit(np.cross(wide, way))
        over = np.where((normal[:, 2] < 0)[:, None], -1.0, 1.0)
        wide, normal = wide * over, normal * over
        corners = np.stack([place, place + way * size * 0.5 + wide, place + way * size, place + way * size * 0.5 - wide], axis=1)
        normals = np.repeat(normal[:, None], 4, axis=1)
        colours = np.concatenate([np.repeat(tone[:, None], 4, axis=1), np.full((len(place), 4, 1), LEAF)], axis=2)
        first = np.arange(len(place))[:, None, None] * 4
        self.add(corners.reshape(-1, 3), normals.reshape(-1, 3), colours.reshape(-1, 4),
                 (first + np.array([[0, 1, 2], [0, 2, 3]])).reshape(-1, 3), np.tile([[0.5, 0], [1, 0.5], [0.5, 1], [0, 0.5]], (len(place), 1)))
        stalk = np.stack([at, at + (along * 0.55 - UP * droop * 0.3) * length + across * 0.03, at + (along - UP * droop) * length], axis=1)
        self.add(stalk.reshape(-1, 3), np.repeat(face, 3, axis=0), np.concatenate(
            [np.repeat(colour[:, None], 3, axis=1) * 0.9, np.full((len(at), 3, 1), LEAF)], axis=2).reshape(-1, 4), np.arange(len(at) * 3).reshape(-1, 3))

    def spines(self, at: np.ndarray, along: np.ndarray, length: np.ndarray, width: float, colour: np.ndarray) -> None:
        """Needles: one slim three-cornered blade each."""
        if not len(at):
            return
        along = _unit(along)
        across = _unit(np.cross(along, self.rng.normal(size=at.shape))) * width / 2
        corners = np.stack([at - across, at + across, at + along * np.asarray(length)[:, None]], axis=1)
        normals = np.repeat(_unit(along * 0.3 + _unit(np.cross(across, along)))[:, None], 3, axis=1)
        colours = np.concatenate([np.repeat(np.broadcast_to(colour, at.shape)[:, None], 3, axis=1),
                                  np.full((len(at), 3, 1), SPINE)], axis=2)
        self.add(corners.reshape(-1, 3), normals.reshape(-1, 3), colours.reshape(-1, 4),
                 np.arange(len(at) * 3).reshape(-1, 3))


def grid(rings: int, sides: int) -> np.ndarray:
    """Triangles of a closed tube of `rings` rings; the outside is the side they run counter-clockwise on."""
    ring, side = np.meshgrid(np.arange(rings - 1), np.arange(sides), indexing="ij")
    a = (ring * sides + side).ravel()
    b = (ring * sides + (side + 1) % sides).ravel()
    return np.concatenate([np.stack([a, b, b + sides], axis=1), np.stack([a, b + sides, a + sides], axis=1)])


def frames(path: np.ndarray) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Two directions across a path and one along it at each point, carried along without twisting."""
    along = _unit(np.gradient(path, axis=0))
    side = np.empty_like(along)
    start = np.array([1.0, 0, 0]) if abs(along[0][0]) < 0.9 else np.array([0, 1.0, 0])
    current = _unit(start - along[0] * start.dot(along[0]))
    for index, direction in enumerate(along):
        current = _unit(current - direction * current.dot(direction))
        side[index] = current
    return side, np.cross(along, side), along


def smooth_path(points: np.ndarray, count: int) -> np.ndarray:
    """A curve through a few points (Catmull-Rom), evenly stepped along its length."""
    points = np.asarray(points, float)
    padded = np.vstack([2 * points[0] - points[1], points, 2 * points[-1] - points[-2]])
    pieces = []
    for index in range(1, len(padded) - 2):
        p0, p1, p2, p3 = padded[index - 1:index + 3]
        t = np.linspace(0, 1, 24, endpoint=False)[:, None]
        pieces.append(0.5 * (2 * p1 + (p2 - p0) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t**2 + (3 * p1 - p0 - 3 * p2 + p3) * t**3))
    curve = np.vstack([*pieces, points[-1:]])
    length = np.concatenate([[0], np.cumsum(np.linalg.norm(np.diff(curve, axis=0), axis=1))])
    wanted = np.linspace(0, length[-1], count)
    return np.stack([np.interp(wanted, length, curve[:, axis]) for axis in range(3)], axis=1)


def tipped(points, count: int, radius: float) -> np.ndarray:
    """A stem's path with extra rings where its tip domes over, so the dome is round and not a cone."""
    path = smooth_path(points, count)
    length = np.linalg.norm(np.diff(path, axis=0), axis=1).sum()
    share = np.linspace(0, 1, count)
    dome = min(1.5 * radius / length, 0.6)
    share = np.concatenate([share[share < 1 - dome], 1 - dome * np.cos(np.linspace(0, math.pi / 2, 12))])
    return np.stack([np.interp(share, np.linspace(0, 1, count), path[:, axis]) for axis in range(3)], axis=1)


def _wander(rng: np.random.Generator, count: int, step: float) -> np.ndarray:
    """A slow random wave along `count` points, about -1 to 1, with features `step` points long."""
    knots = rng.uniform(-1, 1, max(int(count / step) + 3, 4))
    return np.interp(np.linspace(0, len(knots) - 1, count), np.arange(len(knots)), knots)


# --- cacti -----------------------------------------------------------------------------------------------------------

def ribbed(build: Builder, path: np.ndarray, radius: float, ribs: int, *, skin, spine, spine_cm, spine_step_cm: float,
           per_areole: int, foot: float = 0.0, neck: float = 0.0, crown=None, depth: float = 0.2,
           corky_cm: float = 0.0) -> None:
    """A pleated cactus stem along a path: rounded crests, sharp valleys, spines down every crest, a domed tip."""
    rng = build.rng
    length = np.concatenate([[0], np.cumsum(np.linalg.norm(np.diff(path, axis=0), axis=1))])
    left = length[-1] - length
    swell = radius * (1 + 0.05 * _wander(rng, len(path), 9))
    # The tip is a dome one and a half radii long; an arm leaves its trunk through a neck.
    dome = np.sqrt(np.clip(1 - (1 - np.clip(left / (1.5 * radius), 0, 1)) ** 2, 0, 1))
    swell = swell * np.maximum(dome, 0.02)
    if neck:
        swell = swell * (1 - neck * np.exp(-length / (1.2 * radius)))
    if foot:
        swell = swell * (1 - foot * np.exp(-length / (5 * radius)))
    side, across, along = frames(path)
    per_rib = 6
    turn = np.arange(ribs * per_rib) / (ribs * per_rib) * 2 * math.pi
    phase = np.arange(ribs * per_rib) % per_rib / per_rib  # 0 at a crest, 0.5 in a valley
    crest = np.abs(np.cos(math.pi * phase)) ** 0.8
    # Each rib stands a little differently, and pleats close up toward the tip.
    own = np.repeat(1 + 0.06 * rng.normal(size=ribs), per_rib)
    profile = (1 - depth * (1 - crest)) * own
    out = np.cos(turn)[None, :, None] * side[:, None] + np.sin(turn)[None, :, None] * across[:, None]
    round_ = np.cross(np.broadcast_to(along[:, None], out.shape), out)
    slope = np.gradient(np.concatenate([profile[-1:], profile, profile[:1]]))[1:-1] / (turn[1] - turn[0])
    positions = path[:, None] + out * (swell[:, None] * profile)[..., None]
    normals = out * profile[None, :, None] - round_ * slope[None, :, None]
    taper = -np.gradient(swell, length)
    normals = _unit(normals) + along[:, None] * np.clip(taper, -0.5, 4)[:, None, None]
    # Skin: deep in a valley it is darker and greener, on a crest worn and pale; old skin at the foot turns to cork.
    skin = np.asarray(skin, float)
    rings = len(path)
    tone = 1 + 0.10 * _wander(rng, rings, 14)[:, None] + 0.05 * rng.normal(size=(rings, len(turn)))
    colour = skin[None, None] * (0.62 + 0.45 * crest)[None, :, None] * tone[..., None]
    if corky_cm:
        reach = corky_cm * (1 + 0.45 * np.repeat(rng.uniform(-1, 1, ribs), per_rib))
        cork = np.clip(1.15 - length[:, None] / reach[None], 0, 1) ** 0.7
        cork = np.clip(cork + 0.25 * rng.normal(size=cork.shape) * (cork > 0) * (cork < 1), 0, 1)
        colour = colour * (1 - cork[..., None]) + np.array([0.19, 0.155, 0.115]) * cork[..., None] * (0.7 + 0.4 * crest)[None, :, None]
    if crown is not None:
        fresh = np.exp(-left / (0.6 * radius))[:, None, None]
        colour = colour * (1 - 0.7 * fresh) + np.asarray(crown) * 0.7 * fresh
    colours = np.concatenate([colour, np.full((*colour.shape[:2], 1), WOOD)], axis=2)
    build.add(positions.reshape(-1, 3), normals.reshape(-1, 3), colours.reshape(-1, 4), grid(rings, len(turn)))
    # Areoles: a cushion of spines every few centimetres down each crest.
    step = max(int(round(spine_step_cm / max(length[1] - length[0], 1e-6))), 1)
    rows = np.arange(step, rings - 1, step)
    row, rib = np.meshgrid(rows, np.arange(ribs), indexing="ij")
    row = np.clip(row + rng.integers(-1, 2, row.shape), 0, rings - 1).ravel()
    column = (rib * per_rib).ravel()
    at, outward, up = positions[row, column], out[row, column], along[row]
    at, outward, up = (np.repeat(values, per_areole, axis=0) for values in (at, outward, up))
    fan = rng.normal(size=at.shape)
    way = _unit(outward + 0.75 * fan + up * rng.normal(0, 0.3, (len(at), 1)))
    size = rng.uniform(*spine_cm, len(at)) * np.clip(np.repeat(swell[row] / radius, per_areole), 0.35, 1)
    pale = np.asarray(spine) * rng.uniform(0.6, 1.25, (len(at), 1))
    build.spines(at - outward * 0.2, way, size, 0.16, pale)


def saguaro(rng: np.random.Generator, height: float, arms: int) -> Mesh:
    build = Builder(rng)
    radius = np.interp(height, [100, 300, 600, 900, 1200], [11, 17, 22, 26, 28]) * rng.uniform(0.92, 1.08)
    skin, spine = np.array([0.105, 0.135, 0.062]) * rng.uniform(0.9, 1.1), np.array([0.27, 0.23, 0.165])
    lean = rng.normal(0, 0.018, 2) * height
    trunk = tipped([[0, 0, -12], [lean[0] * 0.2, lean[1] * 0.2, height * 0.35], [lean[0] * 0.6, lean[1] * 0.6, height * 0.7],
                         [lean[0], lean[1], height]], max(int(height / 4.5), 24), radius)
    common = {"skin": skin, "spine": spine, "spine_cm": (1.6, 4.6), "spine_step_cm": 4.5, "per_areole": 5,
              "crown": np.array([0.30, 0.25, 0.15])}
    ribbed(build, trunk, radius, int(np.interp(radius, [10, 30], [13, 23])), foot=0.28,
           corky_cm=height * 0.16 if height > 300 else 0, **common)
    heading = rng.uniform(0, 2 * math.pi)
    for arm in range(arms):
        heading += 2 * math.pi / max(arms, 2) + rng.uniform(-0.6, 0.6)
        start = rng.uniform(0.34, 0.58) * height
        root = np.array([np.interp(start, trunk[:, 2], trunk[:, axis]) for axis in (0, 1)] + [start])
        away = np.array([math.cos(heading), math.sin(heading), 0])
        own = radius * rng.uniform(0.6, 0.82)
        reach = radius + own + rng.uniform(12, 45)
        rise = rng.uniform(0.18, 0.48) * height
        path = tipped([root + away * radius * 0.45, root + away * (radius + own * 0.9) + UP * rng.uniform(-14, 4),
                            root + away * reach + UP * own * 1.5, root + away * (reach + rng.uniform(-6, 10)) + UP * rise * 0.6,
                            root + away * (reach + rng.uniform(-12, 12)) + UP * rise], max(int((rise + reach) / 4.5), 16), own)
        ribbed(build, path, own, int(np.interp(own, [10, 30], [12, 20])), neck=0.3, **common)
    return build.mesh()


def barrel(rng: np.random.Generator, height: float) -> Mesh:
    build = Builder(rng)
    lean = rng.normal(0, 0.09, 2) * height + [0, -0.12 * height]  # an old barrel leans toward the sun
    radius = height * rng.uniform(0.27, 0.34)
    path = tipped([[0, 0, -6], [lean[0] * 0.3, lean[1] * 0.3, height * 0.5], [lean[0], lean[1], height]], 34, radius)
    ribbed(build, path, radius, 21, skin=[0.085, 0.115, 0.05], spine=[0.34, 0.17, 0.10],
           spine_cm=(3.0, 7.0), spine_step_cm=2.6, per_areole=9, foot=0.2, depth=0.27, crown=[0.32, 0.15, 0.07], corky_cm=height * 0.15)
    return build.mesh()


def cholla(rng: np.random.Generator, height: float) -> Mesh:
    """A teddy-bear cholla: a dark trunk under a crown of short joints furred with straw spines."""
    build = Builder(rng)
    trunk = smooth_path([[0, 0, -5], [rng.normal(0, 3), rng.normal(0, 3), height * 0.28],
                         [rng.normal(0, 6), rng.normal(0, 6), height * 0.62]], 14)
    build.tube(trunk, np.linspace(4.2, 2.8, 14), 9, np.array([0.055, 0.042, 0.03]))
    at, way, size = [], [], []

    def joint(root: np.ndarray, direction: np.ndarray, level: int) -> None:
        length = rng.uniform(9, 17) * (1.15 if level < 2 else 0.85)
        end = root + _unit(direction) * length + UP * length * 0.08
        path = smooth_path([root, (root + end) / 2 + rng.normal(0, 0.8, 3), end], 7)
        fat = np.array([1.5, 2.1, 2.3, 2.35, 2.2, 1.7, 0.5])
        fresh = np.clip((root[2] / height - 0.25) / 0.45, 0, 1)
        build.tube(path, fat, 8, np.array([0.08, 0.072, 0.045]) * (1 - fresh) + np.array([0.15, 0.17, 0.085]) * fresh)
        count = 520
        along = rng.integers(0, 6, count)
        out = _unit(np.cross(_unit(end - root), rng.normal(size=(count, 3))))
        at.append(path[along] + (path[along + 1] - path[along]) * rng.random((count, 1)) + out * fat[along][:, None] * 0.9)
        way.append(out + 0.45 * rng.normal(size=(count, 3)))
        size.append(np.stack([rng.uniform(1.4, 3.0, count), np.full(count, 0.35 + 0.65 * fresh)], axis=1))
        if level < 5 and end[2] < height:
            for _ in range(rng.choice([1, 2, 3], p=[0.35, 0.42, 0.23]) if level else 3):
                turn = _unit(_unit(direction) + 0.75 * rng.normal(size=3) + UP * 0.45)
                joint(path[rng.integers(4, 7)], turn, level + 1)

    for station in np.linspace(5, 13, 6):
        heading = rng.uniform(0, 2 * math.pi)
        joint(trunk[int(station)], np.array([math.cos(heading), math.sin(heading), rng.uniform(0.2, 1.0)]), 1)
    at, way, size = np.concatenate(at), np.concatenate(way), np.concatenate(size)
    straw = np.array([0.42, 0.35, 0.20]) * size[:, 1:2] * rng.uniform(0.7, 1.2, (len(at), 1))
    build.spines(at, way, size[:, 0], 0.13, straw)
    return build.mesh()


def prickly_pear(rng: np.random.Generator, spread: float) -> Mesh:
    build = Builder(rng)
    around, down = np.meshgrid(np.linspace(0, 2 * math.pi, 18, endpoint=False), np.linspace(0.0, 1.0, 9), indexing="xy")

    def pad(root: np.ndarray, up: np.ndarray, flat: np.ndarray, size: float, age: int) -> tuple[np.ndarray, np.ndarray, float]:
        up = _unit(up)
        wide = _unit(np.cross(up, flat))
        flat = np.cross(wide, up)
        long = size * rng.uniform(0.95, 1.15)
        broad = size * rng.uniform(0.72, 0.9)
        t = down.ravel()
        # Narrow where it joins, broadest two thirds of the way up.
        outline = np.sin(math.pi * t ** 0.78) ** 0.62 * broad / 2
        thick = 1.5 * np.sin(math.pi * np.clip(t, 0.02, 0.98)) ** 0.5
        x, y = np.cos(around.ravel()), np.sin(around.ravel())
        local = root + up * (t * long)[:, None] + wide * (x * outline)[:, None] + flat * (y * thick)[:, None]
        local += flat * (0.8 * np.sin(3 * x + age) * t)[:, None]
        normal = wide * (x * 0.35)[:, None] + flat * y[:, None] + up * ((t - 0.5) * 0.5)[:, None]
        hue = np.array([0.125, 0.165, 0.085]) if age else np.array([0.13, 0.12, 0.075])
        colour = hue * (1 + 0.10 * rng.normal(size=(len(t), 1))) * rng.uniform(0.85, 1.15)
        colour = colour * (1 - 0.25 * (np.abs(x) > 0.9))[:, None]
        build.add(local, normal, np.column_stack([colour, np.zeros(len(t))]), grid(9, 18))
        spots = 34
        height, across, face = rng.uniform(0.12, 0.98, spots), rng.uniform(-0.9, 0.9, spots), rng.choice([-1.0, 1.0], spots)
        half = np.sin(math.pi * height ** 0.78) ** 0.62 * broad / 2
        spot = root + up * (height * long)[:, None] + wide * (across * half)[:, None] + flat * (face * 1.3 * np.sqrt(1 - across**2))[:, None]
        spot, normal = np.repeat(spot, 3, axis=0), np.repeat(flat * face[:, None], 3, axis=0)
        build.spines(spot, normal + 0.55 * rng.normal(size=spot.shape) - UP * 0.25, rng.uniform(1.8, 4.6, len(spot)), 0.13,
                     np.array([0.45, 0.40, 0.29]) * rng.uniform(0.6, 1.1, (len(spot), 1)))
        return up, flat, long

    def chain(root: np.ndarray, up: np.ndarray, flat: np.ndarray, age: int) -> None:
        up, flat, long = pad(root, up, flat, rng.uniform(17, 24) * (0.9 if age > 2 else 1), age)
        if age >= 4 or (age > 1 and rng.random() < 0.25):
            return
        for _ in range(rng.integers(1, 4 if age < 2 else 3)):
            lean = rng.uniform(-0.75, 0.75)
            wide = np.cross(up, flat)
            top = root + up * long * (0.95 - 0.2 * abs(lean)) + wide * lean * 6
            chain(top, up * 0.8 + wide * lean + UP * 0.35 + flat * rng.normal(0, 0.35), flat + rng.normal(0, 0.6, 3), age + 1)

    for _ in range(max(int(spread / 13), 4)):
        heading, away = rng.uniform(0, 2 * math.pi), abs(rng.normal(0, spread * 0.42))
        out = np.array([math.cos(heading), math.sin(heading), 0])
        chain(out * away - UP * 3, UP + out * rng.uniform(0.1, 0.7), rng.normal(size=3) * [1, 1, 0.1], 0)
    return build.mesh()


# --- woody plants ----------------------------------------------------------------------------------------------------

@dataclass(frozen=True)
class Habit:
    """How a woody plant grows."""

    stems: tuple[int, int]
    stem_radius: float  # cm, of a stem at the ground
    flare: tuple[float, float]  # how far stems lean out, as a slope: 0 upright, 1 at 45 degrees
    levels: int
    forks: tuple[int, int]
    shrink: float  # a fork's length over its parent's
    spread: float  # how far a fork turns from its parent
    lift: float  # how strongly growth turns up; negative weeps
    wander: float
    bark: tuple[float, float, float]
    twig: tuple[float, float, float]
    leaf: tuple[float, float, float]
    leaf_cm: tuple[float, float]  # length, width
    leaves: int  # per twig
    leafy_levels: int = 1  # how many of the last levels carry leaves
    old_leaf: tuple[float, float, float] = (0.24, 0.19, 0.10)
    old_share: float = 0.06
    flower: tuple[float, float, float] | None = None
    flower_share: float = 0.0
    # Leaves made of leaflets: pairs to a leaf, and a leaflet's length and width in cm. None: one plain blade.
    leaflets: tuple[int, float, float] | None = None


HABITS = {
    "creosote": Habit((14, 20), 0.95, (0.15, 1.0), 5, (2, 4), 0.66, 0.55, 0.16, 0.10, (0.13, 0.115, 0.095), (0.15, 0.115, 0.075),
                      (0.105, 0.125, 0.030), (1.5, 0.75), 7, 2, (0.22, 0.17, 0.045), 0.10, (0.55, 0.40, 0.02), 0.035),
    "bursage": Habit((20, 28), 0.45, (0.2, 2.2), 4, (2, 4), 0.60, 0.7, 0.18, 0.13, (0.15, 0.13, 0.105), (0.20, 0.18, 0.145),
                     (0.21, 0.225, 0.15), (1.6, 0.9), 12, 2, (0.27, 0.23, 0.15), 0.22),
    "brittlebush": Habit((18, 24), 0.6, (0.2, 1.7), 3, (3, 5), 0.58, 0.6, 0.25, 0.10, (0.16, 0.14, 0.11), (0.22, 0.20, 0.16),
                         (0.27, 0.285, 0.215), (4.2, 2.3), 13, 2, (0.30, 0.26, 0.17), 0.12),
    "sagebrush": Habit((7, 11), 1.7, (0.2, 1.2), 5, (3, 4), 0.60, 0.6, 0.35, 0.20, (0.14, 0.12, 0.10), (0.20, 0.18, 0.15),
                       (0.215, 0.235, 0.175), (2.3, 0.65), 9, 2, (0.28, 0.25, 0.18), 0.08),
    "saltbush": Habit((10, 16), 1.0, (0.4, 1.4), 4, (2, 4), 0.62, 0.65, 0.12, 0.14, (0.17, 0.15, 0.12), (0.24, 0.215, 0.17),
                      (0.26, 0.265, 0.19), (1.8, 0.8), 11, 2, (0.31, 0.27, 0.18), 0.15),
    "dead_shrub": Habit((9, 14), 0.9, (0.4, 1.5), 4, (2, 4), 0.62, 0.65, 0.10, 0.16, (0.17, 0.15, 0.125), (0.23, 0.205, 0.17),
                        (0.27, 0.22, 0.13), (1.2, 0.5), 1),
    "palo_verde": Habit((4, 6), 6.2, (0.25, 1.0), 7, (2, 4), 0.72, 0.50, 0.14, 0.09, (0.135, 0.15, 0.060), (0.165, 0.195, 0.070),
                        (0.165, 0.200, 0.070), (4.2, 0.8), 7, 2, (0.25, 0.22, 0.08), 0.05, (0.62, 0.47, 0.03), 0.12, (5, 1.05, 0.42)),
    "mesquite": Habit((3, 5), 7.5, (0.3, 1.1), 7, (2, 4), 0.72, 0.58, 0.08, 0.14, (0.075, 0.060, 0.048), (0.12, 0.095, 0.07),
                      (0.095, 0.135, 0.040), (7.5, 1.1), 9, 2, (0.22, 0.18, 0.06), 0.05, None, 0.0, (6, 2.1, 0.48)),
    "juniper": Habit((3, 5), 7.5, (0.1, 0.8), 6, (3, 5), 0.66, 0.55, 0.16, 0.12, (0.15, 0.125, 0.10), (0.13, 0.10, 0.07),
                     (0.075, 0.100, 0.045), (5.5, 1.8), 9, 2, (0.16, 0.13, 0.06), 0.03, None, 0.0, (4, 1.9, 0.42)),
}


def woody(rng: np.random.Generator, kind: str, height: float, spread: float) -> Mesh:
    """A shrub or small tree: stems that fork and fork again, leaves on the last twigs, scaled to its height and spread."""
    habit = HABITS[kind]
    build = Builder(rng)
    limbs: list[tuple[np.ndarray, np.ndarray, int]] = []
    leaf_at, leaf_way = [], []
    first = 1.0
    minimum = 0.0035 * height ** 0.5 * 2.2

    def grow(root: np.ndarray, direction: np.ndarray, length: float, radius: float, level: int) -> None:
        steps = max(7 - level, 4)
        points = [root]
        way = _unit(direction)
        for _ in range(steps):
            way = _unit(way + habit.wander * rng.normal(size=3) + UP * habit.lift / steps)
            points.append(points[-1] + way * length / steps)
        path = np.array(points)
        end = radius * (0.62 if level < habit.levels - 1 else 0.35)
        limbs.append((path, np.linspace(radius, end, len(path)), level))
        if level >= habit.levels - habit.leafy_levels:
            share = 1.0 if level == habit.levels - 1 else 0.5
            count = max(int(habit.leaves * share * rng.uniform(0.6, 1.4)), 1)
            place = rng.uniform(0.12, 1.0, count) * (len(path) - 1)
            low = np.minimum(place.astype(int), len(path) - 2)
            leaf_at.append(path[low] + (path[low + 1] - path[low]) * (place - low)[:, None])
            leaf_way.append(np.repeat(_unit(path[-1] - path[0])[None], count, axis=0) * 0.8 + 0.8 * rng.normal(size=(count, 3)))
        if level == habit.levels - 1:
            return
        for fork in range(rng.integers(habit.forks[0], habit.forks[1] + 1)):
            station = len(path) - 1 if fork == 0 else rng.integers(max(len(path) // 2 - 1, 1), len(path))
            turn = _unit(way + habit.spread * (0.6 if fork == 0 else 1.25) * rng.normal(size=3))
            grow(path[station], turn, length * habit.shrink * rng.uniform(0.75, 1.25), end * (0.92 if fork == 0 else 0.68), level + 1)

    # Stems share the circle out between them, so a crown is full all the way round.
    stems = rng.integers(habit.stems[0], habit.stems[1] + 1)
    for heading in rng.uniform(0, 2 * math.pi) + (np.arange(stems) * 2.39996 + rng.normal(0, 0.25, stems)):
        out = np.array([math.cos(heading), math.sin(heading), 0])
        grow(out * rng.uniform(0, 0.05), UP + out * rng.uniform(*habit.flare), first, 1.0, 0)
    # Grown at any size; set to the wanted one here. Limbs keep round sections because radii are laid on afterwards.
    ends = np.concatenate([path for path, _, _ in limbs])
    tall, wide = np.quantile(ends[:, 2], 0.985), np.quantile(np.hypot(ends[:, 0], ends[:, 1]), 0.95)
    size = np.array([spread / wide, spread / wide, height / tall])

    def shape(place: np.ndarray) -> np.ndarray:
        """To the wanted size, with what strays far outside the crown drawn back toward it."""
        place = place * size
        middle = np.array([0, 0, 0.45 * height])
        far = np.linalg.norm((place - middle) / [spread, spread, 0.55 * height], axis=1)[:, None]
        return middle + (place - middle) * np.where(far > 0.85, (0.85 + 0.35 * (far - 0.85)) / np.maximum(far, 1e-6), 1)

    thick = habit.stem_radius * (height / {"palo_verde": 420, "mesquite": 420, "juniper": 420}.get(kind, 110)) ** 0.8
    bark, twig = np.array(habit.bark), np.array(habit.twig)
    for path, radii, level in limbs:
        place = shape(path)
        place[:, 2] = np.maximum(place[:, 2], 1.0 + 0.02 * height * (level > 0))
        if level == 0:
            place[0, 2] = -4.0
        share = level / max(habit.levels - 1, 1)
        shade = (bark * (1 - share) + twig * share) * rng.uniform(0.82, 1.15)
        rings = shade * (1 + 0.12 * rng.normal(size=(len(place), 1)))
        build.tube(place, np.maximum(radii * thick, minimum), (9 if height > 200 else 6, 6, 5, 4)[level] if level < 4 else 3, rings)
    at = shape(np.concatenate(leaf_at))
    at[:, 2] = np.maximum(at[:, 2], 1.5)
    way = np.concatenate(leaf_way)
    # A big old tree would run to a million faces; past a point more leaves only cost, so the rest are a little larger.
    most = LEAF_FACES_MOST // (4 * habit.leaflets[0] + 1 if habit.leaflets else len(LEAF_FACES))
    spare = max(len(at) / most, 1.0)
    if spare > 1:
        kept = rng.choice(len(at), most, replace=False)
        at, way = at[kept], way[kept]
    count = len(at)
    # Fewer, larger leaves stand in for the thousands of leaflets on a tree; a shrub's are near their true size.
    grow_by = (1.3 if height > 200 else 1.0) * min(spare, 2.0) ** 0.5
    length = habit.leaf_cm[0] * rng.uniform(0.65, 1.3, count) * grow_by
    width = habit.leaf_cm[1] * rng.uniform(0.75, 1.25, count) * grow_by
    colour = np.array(habit.leaf) * rng.uniform(0.72, 1.28, (count, 1)) * (1 + 0.07 * rng.normal(size=(count, 3)))
    old = rng.random(count) < habit.old_share
    colour[old] = np.array(habit.old_leaf) * rng.uniform(0.7, 1.2, (int(old.sum()), 1))
    if habit.flower:
        # Blossom sits at the outside of the crown.
        out = np.hypot(at[:, 0], at[:, 1]) / spread + at[:, 2] / height
        bloom = rng.random(count) < habit.flower_share * np.clip(out, 0, 2)
        colour[bloom] = np.array(habit.flower) * rng.uniform(0.75, 1.15, (int(bloom.sum()), 1))
        length[bloom], width[bloom] = 1.3 * grow_by, 1.3 * grow_by
    else:
        bloom = np.zeros(count, bool)
    if habit.leaflets:
        pairs, long, broad = habit.leaflets
        build.feathers(at[~bloom], way[~bloom], length[~bloom], pairs, (long * grow_by / 1.3, broad * grow_by / 1.3), colour[~bloom])
        build.leaves(at[bloom], way[bloom], length[bloom], width[bloom], colour[bloom])
    else:
        build.leaves(at, way, length, width, colour)
    if kind == "brittlebush":
        _daisies(build, at, height)
    return build.mesh()


def _daisies(build: Builder, leaves: np.ndarray, height: float) -> None:
    """Brittlebush holds its yellow flowers on bare stalks clear of the leaves."""
    rng = build.rng
    top = leaves[leaves[:, 2] > np.quantile(leaves[:, 2], 0.8)]
    for root in top[rng.choice(len(top), min(26, len(top)), replace=False)]:
        tip = root + [rng.normal(0, 4), rng.normal(0, 4), rng.uniform(0.25, 0.45) * height]
        build.tube(smooth_path([root, (root + tip) / 2 + rng.normal(0, 1, 3), tip], 4), np.full(4, 0.12), 3, np.array([0.22, 0.20, 0.10]), 0.6)
        turn = np.linspace(0, 2 * math.pi, 9, endpoint=False)
        out = np.stack([np.cos(turn), np.sin(turn), np.full(9, 0.12)], axis=1)
        build.leaves(np.repeat(tip[None], 9, axis=0), out, np.full(9, 1.5), np.full(9, 0.75), np.tile([0.62, 0.42, 0.01], (9, 1)), 0.8)


def ocotillo(rng: np.random.Generator, height: float) -> Mesh:
    """A sheaf of long thorny canes from one root, leafed out after rain, red at the tips in spring."""
    build = Builder(rng)
    thorns, ways, leaves, stands = [], [], [], []
    for _ in range(rng.integers(15, 27)):
        heading, out = rng.uniform(0, 2 * math.pi), rng.uniform(0.08, 0.62)
        away = np.array([math.cos(heading), math.sin(heading), 0])
        long = height * rng.uniform(0.68, 1.02)
        path = smooth_path([away * 5 - UP * 4, away * long * out * 0.38 + UP * long * 0.34 + rng.normal(0, 4, 3),
                            away * long * out * 0.72 + UP * long * 0.68 + rng.normal(0, 7, 3),
                            away * long * out * 0.92 + UP * long + rng.normal(0, 5, 3)], 30)
        stripe = np.array([0.125, 0.12, 0.085]) * (1 + 0.28 * np.sin(np.arange(30) * 2.1 + heading))[:, None]
        build.tube(path, np.linspace(1.9, 0.5, 30), 7, stripe)
        count = int(long / 1.6)
        place = np.sort(rng.uniform(1.0, 28.5, count))
        low = place.astype(int)
        at = path[low] + (path[low + 1] - path[low]) * (place - low)[:, None]
        side = _unit(np.cross(path[low + 1] - path[low], rng.normal(size=(count, 3))))
        thorns.append(at + side * 0.7)
        ways.append(side)
        leafy = np.repeat(place > 3, 3)
        leaves.append(np.repeat(at + side * 0.8, 3, axis=0)[leafy])
        stands.append((np.repeat(side, 3, axis=0) + 0.6 * rng.normal(size=(count * 3, 3)) + UP * 0.4)[leafy])
        if rng.random() < 0.7:
            petals = 60
            up = _unit(path[-1] - path[-3])
            root = path[-1] + up * rng.uniform(0, 13, (petals, 1))
            build.leaves(root, 0.9 * rng.normal(size=(petals, 3)) + up * 0.6, np.full(petals, 2.4), np.full(petals, 0.8),
                         np.array([0.50, 0.055, 0.02]) * rng.uniform(0.7, 1.2, (petals, 1)), 0.8)
    build.spines(np.concatenate(thorns), np.concatenate(ways), np.full(sum(map(len, thorns)), 2.4), 0.2, np.array([0.20, 0.18, 0.14]))
    at = np.concatenate(leaves)
    build.leaves(at, np.concatenate(stands), rng.uniform(1.4, 2.8, len(at)), rng.uniform(0.6, 1.0, len(at)),
                 np.array([0.095, 0.14, 0.04]) * rng.uniform(0.75, 1.25, (len(at), 1)))
    return build.mesh()


def yucca(rng: np.random.Generator, height: float) -> Mesh:
    """A soaptree yucca: a rosette of stiff blades on a short trunk shaggy with last year's."""
    build = Builder(rng)
    trunk = height * 0.42
    build.tube(np.array([[0, 0, -5], [1, 1, trunk * 0.5], [0, 2, trunk]]), np.array([8.0, 7.0, 6.0]), 9, np.array([0.12, 0.095, 0.07]))
    for live, count in ((True, 170), (False, 130)):
        heading = rng.uniform(0, 2 * math.pi, count)
        rise = rng.uniform(-0.15, 1.45, count) if live else rng.uniform(-1.5, -0.7, count)
        way = np.stack([np.cos(heading) * np.cos(rise), np.sin(heading) * np.cos(rise), np.sin(rise)], axis=1)
        at = np.column_stack([np.zeros((count, 2)), trunk * (np.ones(count) if live else rng.uniform(0.3, 1.0, count))]) + way * 4
        colour = np.array([0.135, 0.17, 0.085] if live else [0.27, 0.215, 0.13]) * rng.uniform(0.8, 1.2, (count, 1))
        length = height * rng.uniform(0.42, 0.6, count)
        # A dead blade hangs down the trunk and stops at the ground.
        length = np.where(way[:, 2] < 0, np.minimum(length, at[:, 2] / np.maximum(-way[:, 2], 1e-3)), length)
        build.leaves(at, way, length, np.full(count, 2.4), colour, 0.35, fold=0.6)
    return build.mesh()


def bunch_grass(rng: np.random.Generator, height: float, green: float = 0.12) -> Mesh:
    """A desert bunch grass: a tight dry tuft, blades arching out, seed heads above."""
    build = Builder(rng)
    count = 190
    heading, away = rng.uniform(0, 2 * math.pi, count), np.abs(rng.normal(0, height * 0.075, count))
    out = np.stack([np.cos(heading), np.sin(heading), np.zeros(count)], axis=1)
    long, bend = height * rng.uniform(0.45, 1.1, count), rng.uniform(0.1, 0.95, count)
    straw = np.where(rng.random((count, 1)) < green, [[0.13, 0.15, 0.055]], [[0.36, 0.285, 0.155]]) * rng.uniform(0.65, 1.15, (count, 1))
    steps = np.linspace(0, 1, 5)
    root = out * away[:, None]
    spine = root[:, None] + out[:, None] * (long * bend)[:, None, None] * steps[None, :, None] ** 1.8 \
        + UP * (long * (1 - 0.32 * bend))[:, None, None] * (steps * (1.25 - 0.25 * steps - 0.28 * bend[:, None] * steps**2))[..., None]
    across = np.stack([-out[:, 1], out[:, 0], np.zeros(count)], axis=1)
    across = _unit(across + 0.5 * rng.normal(size=across.shape))
    width = (rng.uniform(0.16, 0.34, count)[:, None] * (1 - steps**2 * 0.92))[..., None]
    positions = np.concatenate([spine - across[:, None] * width, spine + across[:, None] * width], axis=1)
    normals = np.broadcast_to(_unit(out * 0.6 + UP * 0.8)[:, None], positions.shape)
    shade = np.concatenate([0.55 + 0.55 * steps] * 2)[None, :, None]
    colours = np.concatenate([straw[:, None] * shade, np.full((count, 10, 1), 0.8)], axis=2)
    strip = np.concatenate([[[i, i + 5, i + 6], [i, i + 6, i + 1]] for i in range(4)])
    build.add(positions.reshape(-1, 3), normals.reshape(-1, 3), colours.reshape(-1, 4),
              (np.arange(count)[:, None, None] * 10 + strip[None]).reshape(-1, 3))
    return build.mesh()


# What each plant is built as: a few of each, at the sizes they are drawn at, so scaling only ever nudges one.
VARIANTS = {
    "saguaro_young": [lambda r: saguaro(r, 130, 0), lambda r: saguaro(r, 260, 0)],
    "saguaro": [lambda r: saguaro(r, 420, 0), lambda r: saguaro(r, 560, 1), lambda r: saguaro(r, 680, 2),
                lambda r: saguaro(r, 780, 4), lambda r: saguaro(r, 900, 5)],
    "barrel": [lambda r: barrel(r, 55), lambda r: barrel(r, 85)],
    "cholla": [lambda r: cholla(r, 95), lambda r: cholla(r, 135), lambda r: cholla(r, 115)],
    "prickly_pear": [lambda r: prickly_pear(r, 55), lambda r: prickly_pear(r, 85)],
    "ocotillo": [lambda r: ocotillo(r, 330), lambda r: ocotillo(r, 430)],
    "yucca": [lambda r: yucca(r, 130), lambda r: yucca(r, 190)],
    "palo_verde": [lambda r: woody(r, "palo_verde", 330, 210), lambda r: woody(r, "palo_verde", 430, 270),
                   lambda r: woody(r, "palo_verde", 540, 330)],
    "mesquite": [lambda r: woody(r, "mesquite", 320, 240), lambda r: woody(r, "mesquite", 460, 320)],
    "juniper": [lambda r: woody(r, "juniper", 300, 150), lambda r: woody(r, "juniper", 460, 210)],
    "creosote": [lambda r: woody(r, "creosote", 105, 72), lambda r: woody(r, "creosote", 140, 95), lambda r: woody(r, "creosote", 170, 105)],
    "bursage": [lambda r: woody(r, "bursage", 34, 30), lambda r: woody(r, "bursage", 45, 40), lambda r: woody(r, "bursage", 52, 38)],
    "brittlebush": [lambda r: woody(r, "brittlebush", 58, 48), lambda r: woody(r, "brittlebush", 74, 60)],
    "sagebrush": [lambda r: woody(r, "sagebrush", 70, 48), lambda r: woody(r, "sagebrush", 95, 65), lambda r: woody(r, "sagebrush", 120, 75)],
    "saltbush": [lambda r: woody(r, "saltbush", 55, 48), lambda r: woody(r, "saltbush", 85, 65)],
    "dead_shrub": [lambda r: woody(r, "dead_shrub", 45, 42), lambda r: woody(r, "dead_shrub", 80, 60)],
    "bunch_grass": [lambda r: bunch_grass(r, 34), lambda r: bunch_grass(r, 48), lambda r: bunch_grass(r, 60, 0.25)],
}


def build(kind: str, variant: int, seed: int) -> Mesh:
    """One plant. The same seed gives the same plant; a different one, another of its kind."""
    order = list(VARIANTS).index(kind)
    return VARIANTS[kind][variant](np.random.default_rng([seed, order, variant]))
