"""What the ground is drawn from: tones made here, never the pixels of an aerial picture.

Aerial imagery decides where grass, paving, bare earth and woods lie, and what each one's average colour is. A picture
laid on the ground reads as a picture, near or far, so nothing drawn copies one. The tones here vary the way ground
does, by noise fixed to world coordinates, so neighbouring tiles agree along their shared edge.
"""
from __future__ import annotations

import numpy as np
from scipy import ndimage

VERSION = 2
# How broad a trend of the measured ground may still show, as a tone, in metres. Far wider than anything a picture of
# the place could be recognised by. A prior.
TREND_M = 45.0
# The most a trend may lighten or darken the class's own colour, and how much of its hue it keeps. Priors.
TREND_RANGE = (0.8, 1.25)
TREND_HUE = 0.5
# Sizes in metres and strengths of the unevenness of a field's tone. Priors.
TONE_WAVES = ((9.0, 0.05), (27.0, 0.07), (83.0, 0.06))
# The sizes at which a lawn is lusher here and drier there. Priors.
PATCH_WAVES = ((1.3, 0.18), (4.5, 0.35), (15.0, 0.6), (47.0, 0.7))
# Outlines of land beyond the tile: smoothed over this far, and patches of paving or earth under this size dropped.
FAR_OUTLINE_M = 9.0
FAR_PATCH_MIN_M2 = 3000.0
# Paving is grey. Ground that is not green and this much redder than blue, over an area, is a dry or bare field: the
# split that finds paving only asks how green a place is. (R - B) / (R + G + B) of linear colour, averaged over
# `FIELD_M`; a dry field is drawn between grass and earth. Priors.
FIELD_RED = 0.08
FIELD_M = 24.0
FIELD_GRASS_SHARE = 0.6
FIELD_EARTH = (0.19, 0.145, 0.095)
# A wood's floor and crowns from afar, beside open grass. A prior.
WOOD_SHADE = (0.50, 0.62, 0.52)


def _hash(column: np.ndarray, row: np.ndarray, seed: int) -> np.ndarray:
    """A fixed value from 0 to 1 for each lattice point, the same for any array that asks about it."""
    with np.errstate(over="ignore"):
        mixed = (column.astype(np.int64).astype(np.uint64) * np.uint64(0x9E3779B97F4A7C15)
                 ^ row.astype(np.int64).astype(np.uint64) * np.uint64(0xC2B2AE3D27D4EB4F)
                 ^ np.uint64(seed & 0xFFFFFFFF) * np.uint64(0x165667B19E3779F9))
        mixed = (mixed ^ mixed >> np.uint64(30)) * np.uint64(0xBF58476D1CE4E5B9)
        mixed = (mixed ^ mixed >> np.uint64(27)) * np.uint64(0x94D049BB133111EB)
        mixed ^= mixed >> np.uint64(31)
    return (mixed >> np.uint64(40)).astype(np.float32) / float(1 << 24)


def noise(west: float, north: float, cell_m: float, shape: tuple[int, int], size_m: float, seed: int) -> np.ndarray:
    """Smooth noise about zero, from -1 to 1, on a north-up grid whose first cell is centred at (west, north)."""
    # Turned off the axes, so no row of the lattice lines up with a road or a tile's edge.
    east = (west + np.arange(shape[1]) * cell_m)[None, :]
    up = (north - np.arange(shape[0]) * cell_m)[:, None]
    u, v = (0.8 * east - 0.6 * up) / size_m, (0.6 * east + 0.8 * up) / size_m
    column, row = np.floor(u), np.floor(v)
    fu, fv = (u - column).astype(np.float32), (v - row).astype(np.float32)
    fu, fv = fu * fu * (3 - 2 * fu), fv * fv * (3 - 2 * fv)
    low = _hash(column, row, seed) * (1 - fu) + _hash(column + 1, row, seed) * fu
    high = _hash(column, row + 1, seed) * (1 - fu) + _hash(column + 1, row + 1, seed) * fu
    return 2 * (low * (1 - fv) + high * fv) - 1


def waves(west: float, north: float, cell_m: float, shape: tuple[int, int], sizes, seed: int) -> np.ndarray:
    total = np.zeros(shape, dtype=np.float32)
    for index, (size, strength) in enumerate(sizes):
        total += strength * noise(west, north, cell_m, shape, size, seed + 101 * index)
    return total


def broad(values: np.ndarray, own: np.ndarray, sigma: float) -> np.ndarray:
    """`values` (bands, rows, columns) averaged over `sigma` cells of `own` ground only, and carried on past its edge."""
    own = own.astype(np.float32)
    if not own.any():
        return np.zeros_like(values, dtype=np.float32)
    weight = ndimage.gaussian_filter(own, sigma, mode="nearest")
    mean = [float((band * own).sum() / own.sum()) for band in values]
    # Out of reach of any such ground the class's mean stands in.
    return np.stack([(ndimage.gaussian_filter(band * own, sigma, mode="nearest") + 1e-3 * m) / (weight + 1e-3)
                     for band, m in zip(values, mean, strict=True)]).astype(np.float32)


def grass_tone(measured: np.ndarray, grass: np.ndarray, mean: np.ndarray, west: float, north: float,
               cell_m: float, seed: int) -> np.ndarray:
    """The colour of grass everywhere on the tile, linear: its mean, a very broad measured trend, and made unevenness."""
    luma = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    trend = broad(measured, grass > 0.9, TREND_M / cell_m)
    level = np.tensordot(luma, trend, 1)
    centre = float(level[grass > 0.9].mean()) if (grass > 0.9).any() else 0.0
    if centre <= 1e-5:
        gain, hue = np.ones(grass.shape, np.float32), np.ones_like(trend)
    else:
        gain = np.clip(level / centre, *TREND_RANGE)
        own = trend / np.maximum(level, 1e-5)
        average = own[:, grass > 0.9].mean(axis=1)[:, None, None]
        hue = 1 + TREND_HUE * (np.clip(own / np.maximum(average, 1e-5), 0.8, 1.25) - 1)
    uneven = 1 + waves(west, north, cell_m, grass.shape, TONE_WAVES, seed)
    return np.clip(np.asarray(mean, np.float32)[:, None, None] * hue * gain * uneven, 0, 1)


def lawn_signal(log_ratio: np.ndarray, grass: np.ndarray, west: float, north: float, cell_m: float,
                seed: int) -> np.ndarray:
    """A stand-in for the photo's log ratio over grass: as uneven as the photo, uneven elsewhere.

    Growth and wear are read from how green a spot is beside its surroundings. Read from the photo they redraw the
    photo in blades of grass; here the strength of the pattern is the photo's and its place is not.
    """
    inside = grass > 0.5
    contrast = log_ratio[1] - log_ratio[0]
    if not inside.any():
        return np.zeros_like(log_ratio, dtype=np.float32)
    low, high = np.percentile(contrast[inside], [5, 95])
    pattern = waves(west, north, cell_m, grass.shape, PATCH_WAVES, seed)
    pattern /= max(float(pattern.std()), 1e-6)
    # Most of a lawn is in good heart; dry patches are the exception, and run into it gradually.
    dry = np.clip(0.28 + 0.34 * pattern, 0, 1) ** 1.4
    made = np.float32(high) - dry * np.float32(high - low)
    return np.stack([-made / 2, made / 2, np.zeros_like(made)]).astype(np.float32)


def dry_fields(linear: np.ndarray, open_ground: np.ndarray, cell_m: float) -> np.ndarray:
    """Which cells that are not green are field rather than paving, by the warmth of the ground around them."""
    red = (linear[0] - linear[2]) / np.maximum(linear.sum(axis=0), 1e-4)
    return open_ground & (broad(red[None], open_ground, FIELD_M / cell_m / 2)[0] > FIELD_RED)


def far_ground(labels: np.ndarray, names: list[str], means: list, wood: np.ndarray, west: float, north: float,
               cell_m: float, seed: int) -> np.ndarray:
    """The land beyond the tile as clean areas of its classes' own colours, linear (3, rows, columns)."""
    sigma = FAR_OUTLINE_M / cell_m
    shares = np.stack([ndimage.gaussian_filter((labels == i).astype(np.float32), sigma, mode="nearest")
                       for i in range(len(names))])
    clean = shares.argmax(axis=0)
    if "grass" in names:
        grass = names.index("grass")
        for index in range(len(names)):
            if index == grass:
                continue
            patches, count = ndimage.label(clean == index)
            if count:
                small = np.bincount(patches.ravel()) * cell_m**2 < FAR_PATCH_MIN_M2
                small[0] = False
                clean[small[patches]] = grass
    colour = np.zeros((3, *labels.shape), np.float32)
    for index, mean in enumerate(means):
        share = ndimage.gaussian_filter((clean == index).astype(np.float32), 1.0, mode="nearest")
        colour += share * np.asarray(mean, np.float32)[:, None, None]
    shade = ndimage.gaussian_filter(wood.astype(np.float32), 1.5, mode="nearest")
    green = np.asarray(means[names.index("grass")] if "grass" in names else means[0], np.float32)
    floor = green[:, None, None] * np.asarray(WOOD_SHADE, np.float32)[:, None, None]
    colour = colour * (1 - shade) + floor * shade
    return np.clip(colour * (1 + waves(west, north, cell_m, labels.shape, TONE_WAVES, seed)), 0, 1)


def pavement_tone(linear: np.ndarray) -> np.ndarray:
    """The tone the ground material gives paving of this colour (EnvGenLevelBuild.cpp, the paved layer).

    Asphalt measures about 0.05 new and 0.12 to 0.15 bleached; a photo reads it brighter. The far ground has to
    make the same correction as the near ground, or a lot turns pale where the detailed tile ends.
    """
    linear = np.asarray(linear, dtype=np.float64)
    luma = float(linear @ [0.2126, 0.7152, 0.0722])
    return (luma + 0.25 * (linear - luma)) * [1.0, 1.0, 1.03] * (0.15 * (1 - np.exp(-luma / 0.15)) / max(luma, 1e-3))
