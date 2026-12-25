import numpy as np

from envgen import lie


def test_neighbouring_tiles_share_their_bumps():
    whole = lie.bumps(100.0, 900.0, 0.5, (64, 128), 7)
    right = lie.bumps(100.0 + 40 * 0.5, 900.0, 0.5, (64, 88), 7)
    np.testing.assert_allclose(whole[:, 40:], right, atol=1e-6)
    assert 0.005 < whole.std() < 0.04


def test_water_stands_level_in_a_hollow_and_not_on_a_slope():
    north, east = np.mgrid[0:60, 0:60] * 0.5
    slope = east * 0.02
    assert lie.basins(slope).max() < 1e-9
    away = np.hypot(north - 15, east - 15)
    height = 0.05 * np.minimum(away / 5, 1)
    depth = lie.basins(height)
    wet = depth > 1e-6
    assert wet[30, 30] and not wet[2, 2]
    assert np.ptp((height + depth)[wet]) < 1e-9


def test_a_deep_hollow_is_not_filled_to_the_brim():
    north, east = np.mgrid[0:60, 0:60] * 0.5
    height = np.minimum(np.hypot(north - 15, east - 15) * 0.2, 2.0)
    depth = lie.basins(height)
    assert abs(depth.max() - lie.STANDING_M) < 0.02
    assert lie.encode(depth).max() <= 255 and lie.encode(depth).shape == (59, 59)
