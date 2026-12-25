"""How the ground lies: the small unevenness a survey is too coarse to hold, and where rain stands on it."""

from __future__ import annotations

import numpy as np
from skimage.morphology import reconstruction

from . import drawn

VERSION = 1
# Bumps and hollows as (metres across, centimetres either way). A tuned prior: ground that was graded once and has
# settled, been walked on and driven over since.
BUMPS = ((1.7, 0.7), (4.1, 1.6), (11.0, 2.4))
# Rain fills a hollow this deep at most before it has run off or soaked away. A tuned prior.
STANDING_M = 0.09
# The basin map's 8 bits run from dry to this deep.
FULL_SCALE_M = 0.10


def bumps(west: float, north: float, cell_m: float, shape: tuple[int, int], seed: int) -> np.ndarray:
    """Metres to add to a north-up surface whose first sample is at (west, north). Neighbouring tiles agree."""
    total = np.zeros(shape, dtype=np.float32)
    for index, (size_m, half_cm) in enumerate(BUMPS):
        total += drawn.noise(west, north, cell_m, shape, size_m, seed + 211 + index) * (half_cm / 100)
    return total


def basins(height_m: np.ndarray) -> np.ndarray:
    """How deep water can stand at each sample: up to where the hollow spills over, or STANDING_M over its lowest point."""
    height = np.asarray(height_m, dtype=np.float64)
    start = height + STANDING_M
    # Water runs off over the edge of the tile.
    start[0], start[-1], start[:, 0], start[:, -1] = height[0], height[-1], height[:, 0], height[:, -1]
    return np.maximum(reconstruction(start, height, method="erosion") - height, 0)


def encode(depth_m: np.ndarray) -> np.ndarray:
    """Depths at the vertices as 8-bit values for the cells between them."""
    cells = (depth_m[:-1, :-1] + depth_m[1:, :-1] + depth_m[:-1, 1:] + depth_m[1:, 1:]) / 4
    return np.clip(np.rint(cells / FULL_SCALE_M * 255), 0, 255).astype(np.uint8)
