"""The land past the surround: where it lies, which way it faces, and that it closes up to the surround."""

import numpy as np
import pytest

from envgen import horizon, plants


def _heights(reach, step):
    steps = np.arange(round(2 * reach / step) + 1) * step - reach
    east, north = np.meshgrid(steps, -steps)
    return 200 + 0.05 * north + 400 * np.exp(-((east - 5000) ** 2 + north**2) / 1.5e6)


@pytest.fixture(scope="module")
def made(tmp_path_factory):
    out = tmp_path_factory.mktemp("horizon")
    colour = np.random.default_rng(1).uniform(0.05, 0.3, (3, 90, 90)).astype(np.float32)
    record = horizon.build(_heights(*horizon.NEAR), _heights(*horizon.FAR), 2016.0, 200.0, colour, False, 3, out)
    return record, plants.read(out / record["file"])


def test_a_hill_stands_where_it_is(made):
    _, mesh = made
    at = np.argmin(np.hypot(mesh.positions[:, 0], mesh.positions[:, 1] - 500000))
    assert mesh.positions[at, 2] == pytest.approx(40000 - 100 * 5000**2 / (2 * horizon.EARTH_M), abs=200)
    north = np.argmin(np.hypot(mesh.positions[:, 0] - 600000, mesh.positions[:, 1]))
    assert mesh.positions[north, 2] == pytest.approx(30000 - 100 * 6000**2 / (2 * horizon.EARTH_M), abs=200)


def test_it_faces_up_and_leaves_the_map_open(made):
    record, mesh = made
    a, b, c = (mesh.positions[mesh.triangles[:, corner]].astype(float) for corner in range(3))
    face = np.cross(b - a, c - a)
    assert (face[:, 2] > 0).all()
    assert (np.einsum("ij,ij->i", face, mesh.normals[mesh.triangles[:, 0]]) > 0).all()
    middle = np.abs((a + b + c)[:, :2] / 300).max(axis=1)
    assert 1900 < middle.min() < 2016  # it runs in just under the surround's edge
    assert record["lowest_cm"] == pytest.approx(mesh.positions[:, 2].min(), abs=1)


def test_its_colours_are_the_surrounds(made):
    _, mesh = made
    tones = mesh.colours[:, :3]
    linear = np.where(tones <= 0.04045, tones / 12.92, ((tones + 0.055) / 1.055) ** 2.4)
    assert linear.min() > 0.08 and linear.max() < 0.27
