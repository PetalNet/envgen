"""The land past the surround, out to where the air hides it: real hills from the national elevation model.

Without it a map's surround ends against a flat plane, and a valley has no mountains round it. Two grids, finer near
and coarser far, make one mesh. Its colours are the surround's own drawn ones, spread by noise and by how steep the
land is, so nothing here is a picture either.
"""

from __future__ import annotations

from pathlib import Path

import numpy as np
from scipy import ndimage

from . import plants

VERSION = 1
# (reach from the centre, spacing), in metres. Each grid is square; the first begins where the surround ends.
NEAR = (8000.0, 32.0)
FAR = (32000.0, 128.0)
SINK_M = 8.0  # how far a grid lies under the finer land it runs in beneath
# The earth falls away with distance; the air bends light a little after it.
EARTH_M = 6.371e6 * 7 / 6
# What shrubs add to bare ground seen from too far off to tell them apart.
SHRUBS, SHRUB_SHARE = np.array([0.090, 0.092, 0.050]), 0.30


def windows(centre: tuple[float, float]) -> list[tuple[str, tuple[float, float, float, float], float]]:
    east, north = centre
    return [(name, (east - reach - step, north - reach - step, east + reach + step, north + reach + step), step)
            for name, (reach, step) in (("horizon_near", NEAR), ("horizon_far", FAR))]


def tones(colour: np.ndarray, dry: bool) -> np.ndarray:
    """The surround's colours at the scale of a hillside, linear, darkest first."""
    blurred = np.stack([ndimage.uniform_filter(band, 9)[4::9, 4::9].ravel() for band in colour], axis=1)
    if dry:
        blurred = blurred * (1 - SHRUB_SHARE) + SHRUBS * SHRUB_SHARE
    order = blurred @ [0.2126, 0.7152, 0.0722]
    ranked = blurred[np.argsort(order)]
    # A thousand steps, each the mean of its neighbours in brightness, so that no one odd spot shows as a hill's colour.
    return np.stack([part.mean(axis=0) for part in np.array_split(ranked, min(200, len(ranked)))])


def _noise(shape: tuple[int, int], sizes: tuple[float, ...], rng: np.random.Generator) -> np.ndarray:
    total = sum(field / field.std() for field in (ndimage.gaussian_filter(rng.standard_normal(shape), size) for size in sizes))
    return total / total.std()


def _part(height: np.ndarray, reach: float, step: float, hole: float, palette: np.ndarray, rng: np.random.Generator):
    count = round(2 * reach / step) + 1
    if height.shape != (count, count):
        raise ValueError(f"the horizon's heights are {height.shape}, not {count} square")
    steps = np.arange(count) * step - reach
    east, north = np.meshgrid(steps, -steps)
    away = np.hypot(east, north)
    level = height - away**2 / (2 * EARTH_M)
    to_south, to_east = np.gradient(level, step)
    normals = np.stack([to_south, -to_east, np.ones_like(level)], axis=2)  # x north, y east
    inside = np.maximum(np.abs(east), np.abs(north))
    level = level - SINK_M * (inside < hole)
    # Vegetation and soil change over hundreds of metres; steep ground is barer and greyer than either.
    rank = ndimage.gaussian_filter(_noise(level.shape, (2.0, 6.0, 18.0), rng), 0.6)
    share = 0.5 * (1 + np.tanh(rank * 0.85))
    colour = palette[np.clip((share * len(palette)).astype(int), 0, len(palette) - 1)]
    steep = np.clip((np.hypot(to_south, to_east) - 0.35) / 0.5, 0, 1)[..., None]
    luma = colour @ [0.2126, 0.7152, 0.0722]
    colour = colour * (1 - 0.6 * steep) + 0.6 * steep * luma[..., None] * np.array([1.06, 1.0, 0.92])
    positions = np.stack([north, east, level], axis=2) * 100
    index = np.arange(count * count).reshape(count, count)
    a, b, c, d = index[:-1, :-1].ravel(), index[:-1, 1:].ravel(), index[1:, 1:].ravel(), index[1:, :-1].ravel()
    # Cells wholly under the finer land are left out, but for one row that runs in beneath its edge.
    corner = inside.ravel()
    kept = np.maximum.reduce([corner[a], corner[b], corner[c], corner[d]]) > hole - 0.5 * step
    a, b, c, d = a[kept], b[kept], c[kept], d[kept]
    # Rows run south and columns east: in the engine's axes (x north, y east) this order has its outside up.
    triangles = np.concatenate([np.stack([a, b, c], axis=1), np.stack([a, c, d], axis=1)])
    return positions.reshape(-1, 3), normals.reshape(-1, 3), colour.reshape(-1, 3), triangles


def build(near: np.ndarray, far: np.ndarray, surround_half_m: float, origin_height_m: float, colour: np.ndarray, dry: bool,
          seed: int, out: Path) -> dict:
    """Write `horizon.egm`. Heights are north-up vertices in metres; `colour` is the surround's, linear (3, rows, columns)."""
    rng = np.random.default_rng([seed, 60013])
    palette = tones(colour, dry)
    parts = [_part(near - origin_height_m, *NEAR, surround_half_m, palette, rng), _part(far - origin_height_m, *FAR, NEAR[0], palette, rng)]
    positions, normals, colours, triangles, first = [], [], [], [], 0
    for place, normal, tone, faces in parts:
        used = np.unique(faces)
        renumber = np.zeros(len(place), np.int64)
        renumber[used] = np.arange(len(used)) + first
        positions.append(place[used])
        normals.append(normal[used] / np.linalg.norm(normal[used], axis=1, keepdims=True))
        colours.append(tone[used])
        triangles.append(renumber[faces])
        first += len(used)
    where = np.concatenate(positions)
    mesh = plants.Mesh(where, np.concatenate(normals), np.zeros((first, 2)),
                       np.column_stack([np.concatenate(colours), np.zeros(first)]), np.concatenate(triangles))
    mesh.write(out / "horizon.egm")
    return {"files": ["horizon.egm"], "file": "horizon.egm", "reach_m": FAR[0], "lowest_cm": float(where[:, 2].min()),
            "highest_cm": float(where[:, 2].max()), "triangles": len(mesh.triangles),
            "priors": ["prior: colours past the surround are the surround's own, spread by noise and slope; only the shape is measured"]}
